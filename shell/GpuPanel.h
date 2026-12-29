// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QOpenGLFunctions_3_3_Core>
#include <QOpenGLShaderProgram>
#include <QOpenGLVertexArrayObject>
#include <QOpenGLWidget>
#include <QRegion>
#include <QVector>
#include <memory>

class PanelView;

// The Linux end of the link. Keep a persistent texture and apply damage before drawing.
// Input coordinates come from the same widget rectangle as the OpenGL viewport.
class GpuPanel final : public QOpenGLWidget, protected QOpenGLFunctions_3_3_Core {
  Q_OBJECT
 public:
  static GpuPanel* create(PanelView* view);
  ~GpuPanel() override;
  void changed(const QRect& area);
  void flushUpdate();
  bool isReady() const { return ready_ && isVisible(); }
  bool queueShm(QSize canvas, const QRect& area, const uchar* packedBgrx, quint32 seq, quint32* consumedSeq);
  void clearPendingShm();

 signals:
  void failed();
  void renderer(const QString& name);
 protected:
  void initializeGL() override;
  void resizeGL(int, int) override { redraw_ = true; }
  void paintGL() override;

 private:
  struct PendingShm {
    QSize canvas;
    QRect area;
    const uchar* pixels;
    quint32 seq;
    quint32* consumedSeq;
  };
  static constexpr int kPboSlots = 3;
  using PfnBufferStorage = void (*)(GLenum, GLsizeiptr, const void*, GLbitfield);
  GpuPanel(PanelView* view, const QSurfaceFormat& format, bool immediateFlush, bool usePbo);
  void releaseGL();
  bool ensurePersistentPbos(size_t minBytes);
  void releasePersistentPbos();
  void uploadPacked(const QRect& area, const uchar* data, GLenum glFormat, GLenum glType);
  void drainPendingShmCurrent();
  PanelView* view_;
  std::unique_ptr<QOpenGLShaderProgram> program_;
  QOpenGLVertexArrayObject vao_;
  GLuint texture_ = 0;
  GLuint pbo_[kPboSlots] = {0, 0, 0};
  uchar* pboMap_[kPboSlots] = {nullptr, nullptr, nullptr};
  GLsync pboFence_[kPboSlots] = {nullptr, nullptr, nullptr};
  size_t pboCap_ = 0;
  PfnBufferStorage glBufferStorage_ = nullptr;
  int pboIndex_ = 0;
  QSize allocated_;
  QRegion dirty_;
  QVector<PendingShm> pendingShm_;
  QRect viewport_;
  bool immediateFlush_ = false;
  bool usePbo_ = false;
  bool persistentPbo_ = false;
  bool redraw_ = true;
  bool ready_ = false;
  bool reported_ = false;
};
