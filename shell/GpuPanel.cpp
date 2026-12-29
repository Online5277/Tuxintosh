// SPDX-License-Identifier: GPL-3.0-or-later
#include "GpuPanel.h"

#include <QCoreApplication>
#include <QEvent>
#include <QGuiApplication>
#include <QOffscreenSurface>
#include <QOpenGLContext>
#include <QOpenGLFunctions>
#include <QtMath>
#include <algorithm>
#include <cstring>
#include "PanelView.h"

#ifndef GL_MAP_PERSISTENT_BIT
#define GL_MAP_PERSISTENT_BIT 0x0040
#endif
#ifndef GL_MAP_COHERENT_BIT
#define GL_MAP_COHERENT_BIT 0x0080
#endif

namespace {
constexpr auto vertex = R"(#version 330 core
out vec2 uv;
void main() {
  vec2 v = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
  uv = vec2(v.x, 1.0 - v.y);
  gl_Position = vec4(v * 2.0 - 1.0, 0.0, 1.0);
})";
constexpr auto fragment = R"(#version 330 core
in vec2 uv;
out vec4 color;
uniform sampler2D picture;
void main() {
  color = vec4(texture(picture, uv).rgb, 1.0);
})";
constexpr size_t kPboThresholdBytes = 128 * 1024;
}

GpuPanel* GpuPanel::create(PanelView* view) {
  if (qEnvironmentVariableIntValue("APFELKERN_SOFTWARE") ||
      QGuiApplication::platformName() == "offscreen" || QGuiApplication::platformName() == "minimal")
    return nullptr;
  const bool waylandNoVsync = qEnvironmentVariableIsSet("WAYLAND_DISPLAY") &&
                              qEnvironmentVariable("TUX_VSYNC") != QLatin1String("1");
  const bool immediateFlush = view->unpaced_ || waylandNoVsync ||
                              qEnvironmentVariable("TUX_VSYNC") == QLatin1String("0");
  QSurfaceFormat format;
  format.setRenderableType(QSurfaceFormat::OpenGL);
  format.setVersion(3, 3);
  format.setProfile(QSurfaceFormat::CoreProfile);
  format.setSwapInterval(immediateFlush ? 0 : 1);
  QOpenGLContext probe;
  probe.setFormat(format);
  if (!probe.create() || probe.isOpenGLES() || probe.format().version() < qMakePair(3, 3)) return nullptr;
  QOffscreenSurface surface;
  surface.setFormat(probe.format());
  surface.create();
  if (!surface.isValid() || !probe.makeCurrent(&surface)) return nullptr;
  const QByteArray name(reinterpret_cast<const char*>(probe.functions()->glGetString(GL_RENDERER)));
  probe.doneCurrent();
  const bool software = name.contains("llvmpipe") || name.contains("softpipe") ||
                        name.contains("Software Rasterizer");
  if (name.isEmpty() || (software && !qEnvironmentVariableIntValue("APFELKERN_ALLOW_SOFTWARE_GL")))
    return nullptr;
  // Benchmarks on AMD Radeon 780M (Mesa radeonsi) vs NVIDIA RTX 5050 show PBO
  // orphaning is ~2.6x faster on NVIDIA discrete VRAM but ~5x slower on Mesa
  // unified-memory radeonsi (where direct BGRA glTexSubImage2D is fast).
  const bool usePbo = name.contains("NVIDIA");
  return new GpuPanel(view, format, immediateFlush, usePbo);
}

GpuPanel::GpuPanel(PanelView* view, const QSurfaceFormat& format, bool immediateFlush, bool usePbo)
    : QOpenGLWidget(view), view_(view), immediateFlush_(immediateFlush), usePbo_(usePbo) {
  setFormat(format);
  // Always draw the full textured triangle from our persistent GPU texture
  // (only dirty texels are uploaded). Avoids PartialUpdate/scissor artifacts.
  setUpdateBehavior(QOpenGLWidget::NoPartialUpdate);
  setAttribute(Qt::WA_TransparentForMouseEvents);
  setFocusPolicy(Qt::NoFocus);
  hide();
}

GpuPanel::~GpuPanel() {
  if (context()) disconnect(context(), nullptr, this, nullptr);
  releaseGL();
}

void GpuPanel::releasePersistentPbos() {
  for (int i = 0; i < kPboSlots; ++i) {
    if (pboFence_[i]) {
      glClientWaitSync(pboFence_[i], GL_SYNC_FLUSH_COMMANDS_BIT, 50000000ULL);
      glDeleteSync(pboFence_[i]);
      pboFence_[i] = nullptr;
    }
    if (pbo_[i] && pboMap_[i]) {
      glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo_[i]);
      glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
      pboMap_[i] = nullptr;
    }
  }
  glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
  if (pbo_[0] || pbo_[1] || pbo_[2]) {
    glDeleteBuffers(kPboSlots, pbo_);
    pbo_[0] = pbo_[1] = pbo_[2] = 0;
  }
  pboCap_ = 0;
  persistentPbo_ = false;
}

bool GpuPanel::ensurePersistentPbos(size_t minBytes) {
  const size_t canvasBytes = allocated_.isValid()
                                 ? size_t(allocated_.width()) * size_t(allocated_.height()) * 4
                                 : 0;
  const size_t wanted = std::max(minBytes, canvasBytes);
  if (persistentPbo_ && pboCap_ >= wanted) return true;
  if (!glBufferStorage_ || wanted == 0) return false;

  releasePersistentPbos();
  glGenBuffers(kPboSlots, pbo_);
  while (glGetError() != GL_NO_ERROR) {}

  constexpr GLbitfield kFlags =
      GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
  bool ok = true;
  for (int i = 0; i < kPboSlots; ++i) {
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo_[i]);
    glBufferStorage_(GL_PIXEL_UNPACK_BUFFER, static_cast<GLsizeiptr>(wanted), nullptr, kFlags);
    void* ptr = glMapBufferRange(GL_PIXEL_UNPACK_BUFFER, 0, static_cast<GLsizeiptr>(wanted), kFlags);
    if (!ptr || glGetError() != GL_NO_ERROR) {
      ok = false;
      break;
    }
    pboMap_[i] = static_cast<uchar*>(ptr);
  }
  glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
  if (!ok) {
    releasePersistentPbos();
    glGenBuffers(kPboSlots, pbo_);
    glBufferStorage_ = nullptr;
    return false;
  }
  pboCap_ = wanted;
  pboIndex_ = 0;
  persistentPbo_ = true;
  qInfo() << "Apfelkern persistent-coherent triple PBO ready"
          << (wanted / 1024) << "KiB x" << kPboSlots;
  return true;
}

void GpuPanel::releaseGL() {
  clearPendingShm();
  if (!context()) return;
  makeCurrent();
  releasePersistentPbos();
  glBufferStorage_ = nullptr;
  if (texture_) glDeleteTextures(1, &texture_);
  texture_ = 0;
  allocated_ = {};
  redraw_ = true;
  ready_ = false;
  vao_.destroy();
  program_.reset();
  doneCurrent();
}

void GpuPanel::uploadPacked(const QRect& area, const uchar* data, GLenum glFormat, GLenum glType) {
  const size_t bytes = size_t(area.width()) * size_t(area.height()) * 4;
  glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
  glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
  if (usePbo_ && bytes >= kPboThresholdBytes) {
    if (glBufferStorage_ && ensurePersistentPbos(bytes)) {
      const int slot = pboIndex_;
      pboIndex_ = (pboIndex_ + 1) % kPboSlots;
      if (pboFence_[slot]) {
        // Non-blocking poll first; with 3 slots the GPU upload from 3 frames ago is almost always complete.
        const GLenum status = glClientWaitSync(pboFence_[slot], 0, 0);
        if (status == GL_TIMEOUT_EXPIRED) {
          glClientWaitSync(pboFence_[slot], GL_SYNC_FLUSH_COMMANDS_BIT, 50000000ULL);
        }
        glDeleteSync(pboFence_[slot]);
        pboFence_[slot] = nullptr;
      }
      std::memcpy(pboMap_[slot], data, bytes);
      glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo_[slot]);
      glTexSubImage2D(GL_TEXTURE_2D, 0, area.x(), area.y(), area.width(), area.height(),
                      glFormat, glType, nullptr);
      pboFence_[slot] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
      glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
      return;
    }
    if (pbo_[0] && pbo_[1]) {
      const GLuint pbo = pbo_[pboIndex_];
      pboIndex_ = (pboIndex_ + 1) % kPboSlots;
      glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo);
      glBufferData(GL_PIXEL_UNPACK_BUFFER, static_cast<GLsizeiptr>(bytes), nullptr, GL_STREAM_DRAW);
      void* mapped = glMapBufferRange(
          GL_PIXEL_UNPACK_BUFFER, 0, static_cast<GLsizeiptr>(bytes),
          GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
      if (mapped) {
        std::memcpy(mapped, data, bytes);
        glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
        glTexSubImage2D(GL_TEXTURE_2D, 0, area.x(), area.y(), area.width(), area.height(),
                        glFormat, glType, nullptr);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        return;
      }
      glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    }
  }
  glTexSubImage2D(GL_TEXTURE_2D, 0, area.x(), area.y(), area.width(), area.height(),
                  glFormat, glType, data);
}

void GpuPanel::clearPendingShm() {
  for (const auto& entry : std::as_const(pendingShm_)) {
    if (entry.consumedSeq) __atomic_store_n(entry.consumedSeq, entry.seq, __ATOMIC_RELEASE);
  }
  pendingShm_.clear();
}

void GpuPanel::drainPendingShmCurrent() {
  if (pendingShm_.isEmpty()) return;
  QElapsedTimer timer;
  timer.start();
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, texture_);
  const int count = pendingShm_.size();
  for (int i = 0; i < count; ++i) {
    const auto& entry = pendingShm_[i];
    bool superseded = false;
    for (int j = i + 1; j < count; ++j) {
      const auto& later = pendingShm_[j];
      if (later.area == QRect(QPoint(), later.canvas) ||
          (later.canvas == entry.canvas && later.area.contains(entry.area))) {
        superseded = true;
        break;
      }
    }
    if (superseded) {
      if (entry.consumedSeq) __atomic_store_n(entry.consumedSeq, entry.seq, __ATOMIC_RELEASE);
      continue;
    }
    if (allocated_ != entry.canvas) {
      glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
      glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, entry.canvas.width(), entry.canvas.height(), 0,
                   GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, nullptr);
      allocated_ = entry.canvas;
      redraw_ = true;
    }
    uploadPacked(entry.area, entry.pixels, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV);
    if (entry.consumedSeq) __atomic_store_n(entry.consumedSeq, entry.seq, __ATOMIC_RELEASE);
  }
  pendingShm_.clear();
  view_->recordUploadNs(timer.nsecsElapsed());
}

bool GpuPanel::queueShm(QSize canvas, const QRect& area, const uchar* packedBgrx,
                        quint32 seq, quint32* consumedSeq) {
  if (!ready_ || !isVisible() || !context()) return false;
  // Never let more than 2 slots stay queued (3-slot SHM ring): if 2 are already
  // waiting before paintGL ran, upload them now so ikernel never stalls waiting for a slot.
  if (pendingShm_.size() >= 2) {
    makeCurrent();
    drainPendingShmCurrent();
    glBindTexture(GL_TEXTURE_2D, 0);
    doneCurrent();
  }
  pendingShm_.push_back({canvas, area, packedBgrx, seq, consumedSeq});
  update();
  return true;
}

void GpuPanel::changed(const QRect& area) {
  // Separate small updates can be far apart. Bound the number of driver
  // calls if many packets arrive before Qt gets to paint.
  if (area == view_->image_.rect()) dirty_ = area;
  else {
    dirty_ += area;
    if (dirty_.rectCount() > 8) dirty_ = dirty_.boundingRect();
  }
  update();
}

void GpuPanel::flushUpdate() {
  if (immediateFlush_ && ready_ && isVisible()) {
    // Flush once per drained socket batch so high-refresh Wayland/XWayland
    // frames present immediately without blocking intermediate packet reads.
    QCoreApplication::sendPostedEvents(window(), QEvent::UpdateRequest);
  }
}

void GpuPanel::initializeGL() {
  if (!initializeOpenGLFunctions()) {
    emit failed();
    return;
  }
  connect(context(), &QOpenGLContext::aboutToBeDestroyed, this, &GpuPanel::releaseGL,
          Qt::DirectConnection);
  program_ = std::make_unique<QOpenGLShaderProgram>();
  if (!program_->addShaderFromSourceCode(QOpenGLShader::Vertex, vertex) ||
      !program_->addShaderFromSourceCode(QOpenGLShader::Fragment, fragment) ||
      !program_->link() || !vao_.create()) {
    qWarning() << "Apfelkern display shader failed" << program_->log();
    emit failed();
    return;
  }
  glGenTextures(1, &texture_);
  glBindTexture(GL_TEXTURE_2D, texture_);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  if (usePbo_) {
    glGenBuffers(kPboSlots, pbo_);
    const bool hasStorage = (context()->format().version() >= qMakePair(4, 4)) ||
                            context()->hasExtension("GL_ARB_buffer_storage");
    if (hasStorage) {
      glBufferStorage_ =
          reinterpret_cast<PfnBufferStorage>(context()->getProcAddress("glBufferStorage"));
    }
  }
  // The sampler's default texture unit is zero.
  redraw_ = true;
  ready_ = true;
}

void GpuPanel::paintGL() {
  glDisable(GL_SCISSOR_TEST);
  glDisable(GL_BLEND);
  glDisable(GL_DEPTH_TEST);
  const QImage& image = view_->image_;
  if (!ready_ || !view_->on_ || (image.isNull() && !allocated_.isValid())) {
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    redraw_ = true;
    return;
  }
  const QRectF r = view_->pictureRect();
  const qreal dpr = devicePixelRatioF();
  const int x = qRound(r.left()*dpr), y = qRound((height()-r.bottom())*dpr);
  const QRect viewport(x, y, qRound(r.right()*dpr)-x, qRound((height()-r.top())*dpr)-y);
  const QSize fullSize(qRound(width()*dpr), qRound(height()*dpr));
  if (viewport.topLeft() != QPoint(0, 0) || viewport.size() != fullSize) {
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
  }
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, texture_);
  bool resizedAlloc = false;
  if (!pendingShm_.isEmpty()) {
    const QSize prev = allocated_;
    drainPendingShmCurrent();
    resizedAlloc = (allocated_ != prev);
  }
  const bool bgrx = image.format() == QImage::Format_RGB32;
  const GLenum glFormat = bgrx ? GL_BGRA : GL_RGBA;
  const GLenum glType = bgrx ? GL_UNSIGNED_INT_8_8_8_8_REV : GL_UNSIGNED_BYTE;
  glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
  if (!image.isNull() && allocated_ != image.size()) {
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, image.width(), image.height(), 0,
                 glFormat, glType, image.constBits());
    allocated_ = image.size();
    resizedAlloc = true;
  } else if (!dirty_.isEmpty() && !image.isNull()) {
    glPixelStorei(GL_UNPACK_ROW_LENGTH, static_cast<GLint>(image.bytesPerLine() / 4));
    for (const QRect& area : std::as_const(dirty_)) {
      if (area.width() == image.width() &&
          size_t(area.width()) * size_t(area.height()) * 4 >= kPboThresholdBytes) {
        uploadPacked(area, image.constScanLine(area.y()), glFormat, glType);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, static_cast<GLint>(image.bytesPerLine() / 4));
      } else {
        glTexSubImage2D(GL_TEXTURE_2D, 0, area.x(), area.y(), area.width(), area.height(),
                        glFormat, glType, image.constScanLine(area.y()) + 4 * area.x());
      }
    }
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
  }
  glViewport(x, y, viewport.width(), viewport.height());
  QOpenGLVertexArrayObject::Binder binding(&vao_);
  program_->bind();
  glDrawArrays(GL_TRIANGLES, 0, 3);
  dirty_ = QRegion();
  redraw_ = false;
  viewport_ = viewport;
  program_->release();
  glBindTexture(GL_TEXTURE_2D, 0);
  // Only check glGetError() on texture allocation/resize or first frame; calling
  // glGetError() every frame forces a synchronous GL pipeline flush on Mesa.
  if (resizedAlloc || !reported_) {
    if (glGetError() != GL_NO_ERROR) {
      ready_ = false;
      emit failed();
      return;
    }
  }
  view_->framePainted();
  if (!reported_) {
    reported_ = true;
    const auto name = QString::fromLatin1(reinterpret_cast<const char*>(glGetString(GL_RENDERER)));
    qInfo().noquote() << "Apfelkern OpenGL display" << name << allocated_;
    qInfo() << "Apfelkern swap interval requested" << (immediateFlush_ ? 0 : 1)
            << "context" << context()->format().swapInterval()
            << "Qt default" << QSurfaceFormat::defaultFormat().swapInterval();
    emit renderer(name);
  }
}
