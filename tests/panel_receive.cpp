// SPDX-License-Identifier: GPL-3.0-or-later
// Built and run by panel_receive.sh in an isolated loopback namespace.
#include "PanelLink.h"
#include "panel_link.h"

#include <QCoreApplication>
#include <QTcpServer>
#include <QThread>
#include <QtEndian>
#include <cassert>
#include <cstdio>
#include <sys/socket.h>
#include <unistd.h>

// Only recv references linked into this fixture are wrapped. Qt's own
// buffered reads remain inside its shared library and do not contribute.
static size_t directBytes = 0;
extern "C" ssize_t __real_recv(int, void*, size_t, int);
extern "C" ssize_t __wrap_recv(int fd, void* dst, size_t size, int flags) {
  const ssize_t n = __real_recv(fd, dst, size, flags);
  if (n > 0) directBytes += size_t(n);
  return n;
}

static QByteArray words(std::initializer_list<quint32> values) {
  QByteArray bytes;
  for (auto v : values) {
    v = qToLittleEndian(v);
    bytes.append(reinterpret_cast<const char*>(&v), sizeof v);
  }
  return bytes;
}

static void step() {
  QCoreApplication::processEvents(QEventLoop::AllEvents, 2);
  QThread::msleep(1);
}

int main(int argc, char** argv) {
  alarm(15);
  QCoreApplication app(argc, argv);
  QTcpServer server;
  assert(server.listen(QHostAddress::LocalHost));
  constexpr int w = 1920, h = 1080;
  QByteArray pixels(w*h*4, Qt::Uninitialized);
  for (int i = 0; i < pixels.size(); ++i) pixels[i] = char((i * 13 + i / 1024) % 253);
  const auto left = words({kPanelBgrx, w, h, 11, 0, 0, w, h});
  const auto right = words({kPanelBgrx2, w, h, 12, 0, 0, w, h});
  const auto patch = words({kPanelBgrx2, w, h, 13, w-1, h-1, 1, 1}) + "abcd";

  PanelLink link;
  link.enableNativeFrames(true);
  link.enableSecondDisplay();
  int frames = 0;
  QObject::connect(&link, &PanelLink::frame, [&](const QImage& image, quint32 seq, bool head) {
    assert(head == (frames == 1) && seq == (head ? 12 : 11));
    assert(image.size() == QSize(w, h) && image.format() == QImage::Format_RGB32);
    assert(image.sizeInBytes() == pixels.size());
    assert(!memcmp(image.constBits(), pixels.constData(), pixels.size()));
    ++frames;
  });
  QObject::connect(&link, &PanelLink::patch, [&](QSize size, QRect area, QByteArrayView data, bool head) {
    assert(frames == 2 && head && size == QSize(w, h));
    assert(area == QRect(w-1, h-1, 1, 1) && data == QByteArrayView("abcd"));
    ++frames;
  });
  link.start(server.serverPort());
  auto connectPanel = [&] {
    while (!server.hasPendingConnections()) step();
    auto* peer = server.nextPendingConnection();
    peer->setSocketOption(QAbstractSocket::LowDelayOption, 1);
    auto hello = words({kPanelPower, 1, 72, kPanelBgrx});
    assert(peer->write(hello) == hello.size());
    while (peer->bytesAvailable() < 40) step();
    assert(peer->read(20) == words({kPanelBgrx, 1, kPanelBgrx2, 0, 0}));
    assert(peer->read(20) == words({kPanelBgrx, 0, kPanelRelative, 0, 0}));
    return peer;
  };
  auto* peer = connectPanel();
  auto send = [&](const QByteArray& data) {
    assert(peer->write(data) == data.size());
    do step(); while (peer->bytesToWrite());
    step();
  };

  // Both control and payload boundaries can fall anywhere. No partial
  // image may be published, including when a second head follows it.
  send(left.first(7));
  send(left.sliced(7, 24));
  send(left.last(1));
  send(pixels.first(15));
  send(pixels.sliced(15, pixels.size() - 16));
  assert(frames == 0);
  send(pixels.last(1) + right + pixels + patch);
  while (frames < 3) step();
  assert(frames == 3);
  const bool direct = !qEnvironmentVariableIntValue("TUX_PANEL_BUFFERED");
  assert((directBytes > 0) == direct);

  // Closing a partial frame must reset the cap, canvas and pending read.
  send(left + pixels.first(32000));
  peer->disconnectFromHost();
  peer = connectPanel();
  const size_t beforeReconnectFrame = directBytes;
  send(left + pixels);
  while (frames < 4) step();
  assert(frames == 4);
  assert((directBytes > beforeReconnectFrame) == direct);
  // An invalid rectangle after a valid full frame is never consumed.
  send(words({kPanelBgrx, w, h, 14, w-1, h-1, 2, 1}));
  while (link.connected()) step();
  link.stop();
  assert(frames == 4);
  std::printf("Panel receive passed, direct recv bytes=%zu\n", directBytes);
}
