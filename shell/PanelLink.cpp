// SPDX-License-Identifier: GPL-3.0-or-later

#include "PanelLink.h"

#include <QHostAddress>
#include <QtEndian>
#include <cstring>
#include <algorithm>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "panel_link.h"

PanelLink::PanelLink(QObject* parent) : QObject(parent) {
  retry_.setInterval(250);
  connect(&retry_, &QTimer::timeout, this, [this] {
    if (wanted_ && socket_.state() == QAbstractSocket::UnconnectedState)
      socket_.connectToHost(QStringLiteral("127.0.0.1"), port_);
  });
  connect(&socket_, &QTcpSocket::connected, this, [this] {
    socket_.setSocketOption(QAbstractSocket::LowDelayOption, 1);
    socket_.setSocketOption(QAbstractSocket::ReceiveBufferSizeSocketOption, 4 * 1024 * 1024);
    resetInput();
    emit connectedChanged(true);
  });
  connect(&socket_, &QTcpSocket::disconnected, this, [this] { emit connectedChanged(false); });
  connect(&socket_, &QTcpSocket::readyRead, this, &PanelLink::read);
}

PanelLink::~PanelLink() { unmapShm(); }

void PanelLink::start(quint16 port) {
  port_ = port;
  wanted_ = true;
  retry_.start();
}

void PanelLink::stop() {
  wanted_ = false;
  retry_.stop();
  socket_.abort();
  resetInput();
}

void PanelLink::unmapShm() {
  if (shmBase_) {
    emit shmReset();
    munmap(shmBase_, shmSize_);
    shmBase_ = nullptr;
    shmSize_ = 0;
    shmSlotBytes_ = 0;
  }
}

void PanelLink::resetInput() {
  unmapShm();
  receiving_ = displayed_[0] = displayed_[1] = QImage();
  secondary_ = false;
  patchBytes_.clear();
  negotiated_ = queriedRelative_ = relative_ = hostMotion_ = queriedShm_ = false;
  pixelMotion_ = false;
  forgetDesktopPointer();
  canvas_[0] = canvas_[1] = {};
  area_ = {};
  payloadRead_ = payloadSize_ = 0;
}

// Consume only complete headers. Leave fragmented headers in Qt's socket
// buffer, then read the payload into its final storage over as many readyRead
// calls as necessary. A single notification can also carry several packets.
bool PanelLink::beginMessage() {
  if (socket_.bytesAvailable() < kPanelServerHeader) return false;
  char header[2 * kPanelServerHeader];
  const qint64 got = socket_.peek(header, sizeof header);
  if (got < kPanelServerHeader) return false;
  quint32 h[4];
  qFromLittleEndian<quint32>(header, 4, h);
  if (h[0] == kPanelShm) {
    secondary_ = false;
    const quint32 kind = h[1] & 0xffu;
    if (kind == kPanelShmOffer) {
      const quint32 slotBytes = h[2];
      const quint32 pathLen = h[3];
      if (!pathLen || pathLen >= 128 || slotBytes < 4096 || slotBytes > 64u * 1024u * 1024u) {
        socket_.abort();
        return false;
      }
      if (socket_.bytesAvailable() < kPanelServerHeader + pathLen) return false;
      if (socket_.skip(kPanelServerHeader) != kPanelServerHeader) { socket_.abort(); return false; }
      QByteArray path = socket_.read(pathLen);
      if (path.size() != qsizetype(pathLen)) { socket_.abort(); return false; }
      if (!shmBase_ && socket_.peerAddress().isLoopback() &&
          path.startsWith("/dev/shm/apfelkern-fb-") && !path.contains("..") && !path.contains('\0')) {
        const size_t expected = size_t{kPanelShmHeaderBytes} + size_t{kPanelShmSlots} * slotBytes;
        const int fd = open(path.constData(), O_RDWR | O_CLOEXEC);
        if (fd >= 0) {
          struct stat st{};
          if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == getuid() &&
              static_cast<size_t>(st.st_size) == expected) {
            void* map = mmap(nullptr, expected, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (map != MAP_FAILED) {
#ifdef MADV_HUGEPAGE
              madvise(map, expected, MADV_HUGEPAGE);
#endif
              __atomic_thread_fence(__ATOMIC_ACQUIRE);
              const auto* sh = static_cast<const PanelShmHeader*>(map);
              if (sh->magic == kPanelShm && sh->version == kPanelShmVersion &&
                  sh->slot_count == kPanelShmSlots && sh->slot_bytes == slotBytes) {
                shmBase_ = static_cast<quint8*>(map);
                shmSize_ = expected;
                shmSlotBytes_ = slotBytes;
                const quint32 ack[5] = {kPanelShm, 1, 0, 0, 0};
                send(ack);
                qInfo() << "Apfelkern zero-copy shared-memory panel link active"
                        << (slotBytes / (1024 * 1024)) << "MiB x" << kPanelShmSlots;
              } else {
                munmap(map, expected);
              }
            }
          }
          close(fd);
        }
      }
      return true;
    }
    if (kind == kPanelShmFrame) {
      if (got < 2 * kPanelServerHeader) return false;
      if (socket_.skip(2 * kPanelServerHeader) != 2 * kPanelServerHeader) { socket_.abort(); return false; }
      const quint32 slot = (h[1] >> 8) & 0xffu;
      const quint32 screenW = h[2], screenH = h[3];
      quint32 a[4];
      qFromLittleEndian<quint32>(header + kPanelServerHeader, 4, a);
      const quint32 frameSeq = a[0];
      const quint32 px = a[1], py = a[2];
      const quint32 pw = a[3] & 0xffffu, ph = a[3] >> 16;
      const qsizetype bytes = static_cast<qsizetype>(pw) * ph * 4;
      if (!shmBase_ || slot >= kPanelShmSlots || !screenW || !screenH || screenW > 8192 || screenH > 8192 ||
          px >= screenW || py >= screenH || !pw || !ph || pw > screenW - px || ph > screenH - py ||
          bytes <= 0 || static_cast<quint64>(bytes) > shmSlotBytes_) {
        socket_.abort();
        return false;
      }
      __atomic_thread_fence(__ATOMIC_ACQUIRE);
      const QSize screen(screenW, screenH);
      const QRect patchRect(px, py, pw, ph);
      if (canvas_[0].isEmpty()) qInfo() << "Apfelkern native BGRX shared-memory updates" << screen;
      canvas_[0] = screen;
      const uchar* pixels = shmBase_ + kPanelShmHeaderBytes + size_t{slot} * shmSlotBytes_;
      auto* sh = reinterpret_cast<PanelShmHeader*>(shmBase_);
      emit shmPatch(screen, patchRect, pixels, bytes, frameSeq, &sh->consumed_seq);
      return true;
    }
    socket_.abort();
    return false;
  }
  secondary_ = h[0] == kPanelBgrx2 || h[0] == kPanelFrame2;
  if (secondary_ && (!dual_ || !negotiated_)) { socket_.abort(); return false; }
  const bool bgrx = h[0] == kPanelBgrx || h[0] == kPanelBgrx2;
  const int headerSize = bgrx ? 2 * kPanelServerHeader : kPanelServerHeader;
  if (got < headerSize) return false;
  if (socket_.skip(headerSize) != headerSize) { socket_.abort(); return false; }
  if (!bgrx && h[0] != kPanelFrame && h[0] != kPanelFrame2) {
    if (h[0] == kPanelPower) {
      if (native_ && !negotiated_ && h[3] == kPanelBgrx) {
        const quint32 request[5] = {kPanelBgrx, 1, dual_ ? quint32(kPanelBgrx2) : 0u, 0, 0};
        send(request);
        negotiated_ = true;
      }
      if (!queriedRelative_ && h[3] == kPanelBgrx) {
        // Old IDBX servers ignore unknown requests. Never send those servers IDRM.
        const quint32 query[5] = {kPanelBgrx, 0, kPanelRelative, 0, 0};
        send(query);
        queriedRelative_ = true;
      }
      if (native_ && directImages_ && !queriedShm_ && h[3] == kPanelBgrx &&
          socket_.peerAddress().isLoopback() && !qEnvironmentVariableIntValue("TUX_NO_PANEL_SHM")) {
        const quint32 shmQuery[5] = {kPanelBgrx, 0, kPanelShm, 0, 0};
        send(shmQuery);
        queriedShm_ = true;
      }
      emit power(h[1] != 0, h[2]);
    } else if (h[0] == kPanelRelative && queriedRelative_ && !relative_ && h[1] == 1 && !h[3]) {
      relative_ = true;
      pixelMotion_ = h[2] & 1u;
      hostMotion_ = pixelMotion_ && !qEnvironmentVariableIntValue("TUX_RAW_MOUSE");
      emit relativeAvailable();
    }
    return true;
  }

  const quint32 limit = bgrx ? 8192 : 16384;
  if (!h[1] || !h[2] || h[1] > limit || h[2] > limit || (bgrx && !negotiated_)) {
    socket_.abort();
    return false;
  }
  const QSize screen(h[1], h[2]);
  const QRect full(QPoint(), screen);
  area_ = {};
  if (bgrx) {
    quint32 a[4];
    qFromLittleEndian<quint32>(header + kPanelServerHeader, 4, a);
    if (a[0] >= h[1] || a[1] >= h[2] || !a[2] || !a[3] ||
        a[2] > h[1]-a[0] || a[3] > h[2]-a[1]) { socket_.abort(); return false; }
    const QRect patch(a[0], a[1], a[2], a[3]);
    if (canvas_[secondary_] != screen && patch != full) { socket_.abort(); return false; }
    if (canvas_[secondary_].isEmpty()) qInfo() << "Apfelkern native BGRX display updates" << screen << "display" << (secondary_ ? 2 : 1);
    canvas_[secondary_] = screen;
    if (!directImages_ || patch != full) area_ = patch;
  } else {
    canvas_[secondary_] = {};
  }
  sequence_ = h[3];
  payloadRead_ = 0;
  if (area_.isEmpty()) {
    const auto format = bgrx ? QImage::Format_RGB32 : QImage::Format_RGBX8888;
    if (receiving_.size() != screen || receiving_.format() != format || !receiving_.isDetached())
      receiving_ = QImage(screen, format);
    if (receiving_.isNull()) { socket_.abort(); return false; }
    payloadSize_ = receiving_.sizeInBytes();
  } else {
    // Leave the view as the sole owner. Otherwise scanLine() would copy the
    // entire previous frame to change even a single pixel.
    displayed_[secondary_] = {};
    payloadSize_ = static_cast<qsizetype>(area_.width()) * area_.height() * 4;
    patchBytes_.resize(payloadSize_);
  }
  return true;
}

void PanelLink::read() {
  bool painted = false;
  while (socket_.bytesAvailable() > 0) {
    if (!payloadSize_) {
      const bool hadShm = shmBase_ != nullptr;
      if (!beginMessage()) break;
      if (!payloadSize_) {
        if (hadShm) painted = true;
        continue;
      }
    }
    char* dst = area_.isEmpty() ? reinterpret_cast<char*>(receiving_.bits()) : patchBytes_.data();
    const qint64 n = socket_.read(dst + payloadRead_,
                                 std::min<qint64>(socket_.bytesAvailable(), payloadSize_ - payloadRead_));
    if (n <= 0) break;
    payloadRead_ += n;
    if (payloadRead_ != payloadSize_) continue;
    payloadRead_ = payloadSize_ = 0;
    painted = true;
    if (area_.isEmpty()) {
      receiving_.swap(displayed_[secondary_]);
      emit frame(displayed_[secondary_], sequence_, secondary_);
    } else {
      emit patch(canvas_[secondary_], area_, QByteArrayView(patchBytes_), secondary_);
    }
  }
  if (painted) emit batchComplete();
}

void PanelLink::send(const quint32 words[5]) {
  if (!connected()) return;
  quint32 le[5];
  for (int i = 0; i < 5; ++i) le[i] = qToLittleEndian(words[i]);
  socket_.write(reinterpret_cast<const char*>(le), sizeof le);
  socket_.flush();
}

void PanelLink::sendTouch(quint32 finger, quint32 phase, float x, float y) {
  quint32 m[5] = {kPanelTouch, finger, phase, 0, 0};
  memcpy(&m[3], &x, 4);
  memcpy(&m[4], &y, 4);
  send(m);
}

void PanelLink::sendPointer(float x, float y, quint32 buttons) {
  forgetDesktopPointer();
  quint32 m[5] = {kPanelPointer, 0, 0, buttons, 0};
  memcpy(&m[1], &x, 4);
  memcpy(&m[2], &y, 4);
  send(m);
}

void PanelLink::sendDesktopPointer(bool right, QSize panel, float x, float y, quint32 buttons) {
  if (panel.isEmpty() || !connected()) return;
  if (!dual_ || !supportsRelative() || !pixelMotion_) {
    // Do not accidentally replay a secondary click on the primary during
    // negotiation. A missing second framebuffer never halves primary input.
    if (!right) sendPointer(x, y, buttons);
    return;
  }
  const int w = panel.width(), h = panel.height();
  const QPoint target((right ? w : 0) + qBound(0, qRound(x * w), w - 1),
                      qBound(0, qRound(y * h), h - 1));
  // XWayland may enumerate these connectors in reverse. Use the panel
  // identity supplied by the view, never the host root's X offset.
  if (!right && (trackedPanel_ != panel || trackedCursor_.x() < w)) {
    sendPointer(x, y, buttons);
  } else {
    if (trackedPanel_ != panel) {
      // The first move after a grab or reconnect may land on the right.
      // Anchor on the primary without a click, then cross in guest pixels.
      trackedCursor_ = QPoint(w - 1, target.y());
      sendPointer(float(w - 1) / w, y, 0);
    }
    const QPoint delta = target - trackedCursor_;
    // Keep button-only packets, including the release after a seam drag.
    sendDelta(delta.x(), delta.y(), buttons, true);
  }
  trackedPanel_ = panel;
  trackedCursor_ = target;
}

void PanelLink::sendRelative(float dx, float dy, quint32 buttons) {
  if (!supportsRelative()) return;
  forgetDesktopPointer();  // F6 owns the cursor independently of Qt positions.
  sendDelta(dx, dy, buttons, useHostMotion());
}

void PanelLink::sendDelta(float dx, float dy, quint32 buttons, bool inPixels) {
  quint32 m[5] = {kPanelRelative, 0, 0, buttons, inPixels ? 1u : 0u};
  memcpy(&m[1], &dx, 4);
  memcpy(&m[2], &dy, 4);
  send(m);
}

void PanelLink::sendKey(quint32 page, quint32 usage, bool down) {
  const quint32 m[5] = {kPanelKey, page, usage, down ? 1u : 0u, 0};
  send(m);
}

void PanelLink::sendWheel(float vertical, float horizontal) {
  quint32 m[5] = {kPanelWheel, 0, 0, 0, 0};
  memcpy(&m[1], &vertical, 4);
  memcpy(&m[2], &horizontal, 4);
  send(m);
}
