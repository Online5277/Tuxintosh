// SPDX-License-Identifier: GPL-3.0-or-later

#include "PanelLink.h"

#include <QtEndian>
#include <cstring>
#include <algorithm>
#include <cerrno>
#include <sys/socket.h>
#include <netinet/in.h>

#include "panel_link.h"

PanelLink::PanelLink(QObject* parent) : QObject(parent) {
  retry_.setInterval(250);
  connect(&retry_, &QTimer::timeout, this, [this] {
    if (wanted_ && socket_.state() == QAbstractSocket::UnconnectedState)
      socket_.connectToHost(QStringLiteral("127.0.0.1"), port_);
  });
  connect(&socket_, &QTcpSocket::connected, this, [this] {
    socket_.setSocketOption(QAbstractSocket::LowDelayOption, 1);
    resetInput();
    sockaddr_in peer{};
    socklen_t len = sizeof peer;
    directRead_ = native_ && !qEnvironmentVariableIntValue("TUX_PANEL_BUFFERED") &&
        !getpeername(socket_.socketDescriptor(), reinterpret_cast<sockaddr*>(&peer), &len) &&
        len == sizeof peer && peer.sin_family == AF_INET &&
        peer.sin_addr.s_addr == htonl(INADDR_LOOPBACK) && peer.sin_port == htons(port_);
    emit connectedChanged(true);
  });
  connect(&socket_, &QTcpSocket::disconnected, this, [this] { emit connectedChanged(false); });
  connect(&socket_, &QTcpSocket::readyRead, this, &PanelLink::read);
}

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

void PanelLink::resetInput() {
  receiving_ = displayed_[0] = displayed_[1] = QImage();
  secondary_ = false;
  if (directRead_) socket_.setReadBufferSize(0);
  directRead_ = false;
  patchBytes_.clear();
  negotiated_ = queriedRelative_ = relative_ = hostMotion_ = false;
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
    if (canvas_[secondary_].isEmpty()) qInfo() << "Tuxintosh native BGRX display updates" << screen << "display" << (secondary_ ? 2 : 1);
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
  // Keep small patches on Qt's normal buffered path. For large native
  // images let Qt wake us for a small prefix, then read the rest in place.
  if (directRead_ && bgrx && payloadSize_ >= 4 * 1024 * 1024)
    socket_.setReadBufferSize(256);
  return true;
}

void PanelLink::read() {
  while (socket_.bytesAvailable() > 0) {
    if (!payloadSize_) {
      if (!beginMessage()) return;
      if (!payloadSize_) continue;
    }
    char* dst = area_.isEmpty() ? reinterpret_cast<char*>(receiving_.bits()) : patchBytes_.data();
    const qint64 n = socket_.read(dst + payloadRead_,
                                 std::min<qint64>(socket_.bytesAvailable(), payloadSize_ - payloadRead_));
    if (n <= 0) return;
    payloadRead_ += n;
    // After Qt has drained its entire buffer, fill the rest of a validated
    // image directly. Stay within this payload, never skip a header or wait
    // for bytes. Resume on the next readyRead if the writer falls behind.
    if (directRead_ && socket_.readBufferSize() && payloadRead_ < payloadSize_ &&
        !socket_.bytesAvailable()) {
      const auto bytes = recv(socket_.socketDescriptor(), dst + payloadRead_,
                              payloadSize_ - payloadRead_, MSG_DONTWAIT);
      if (bytes > 0) payloadRead_ += bytes;
      else if (bytes < 0 && errno != EWOULDBLOCK && errno != EAGAIN && errno != EINTR) {
        directRead_ = false;
        socket_.setReadBufferSize(0);
      }
    }
    if (payloadRead_ != payloadSize_) continue;
    if (directRead_ && socket_.readBufferSize()) socket_.setReadBufferSize(0);
    payloadRead_ = payloadSize_ = 0;
    if (area_.isEmpty()) {
      receiving_.swap(displayed_[secondary_]);
      emit frame(displayed_[secondary_], sequence_, secondary_);
    } else {
      emit patch(canvas_[secondary_], area_, QByteArrayView(patchBytes_), secondary_);
    }
  }
}

void PanelLink::send(const quint32 words[5]) {
  if (!connected()) return;
  quint32 le[5];
  for (int i = 0; i < 5; ++i) le[i] = qToLittleEndian(words[i]);
  socket_.write(reinterpret_cast<const char*>(le), sizeof le);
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
