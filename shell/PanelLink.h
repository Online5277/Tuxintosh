// SPDX-License-Identifier: GPL-3.0-or-later

// The client end of the panel link (link/panel_link.h): frames in, input out.
#pragma once
#include <QImage>
#include <QByteArrayView>
#include <QObject>
#include <QTcpSocket>
#include <QTimer>

class PanelLink : public QObject {
  Q_OBJECT
 public:
  explicit PanelLink(QObject* parent = nullptr);
  ~PanelLink() override;
  // Connects to ikernel's panel port, and tries again until stop().
  void start(quint16 port);
  void stop();
  void enableNativeFrames(bool directImages = false) { native_ = true; directImages_ = directImages; }
  void enableSecondDisplay() { dual_ = native_ = true; }
  bool connected() const { return socket_.state() == QAbstractSocket::ConnectedState; }

  void sendTouch(quint32 finger, quint32 phase, float x, float y);
  void sendKey(quint32 page, quint32 usage, bool down);
  void sendPointer(float x, float y, quint32 buttons);
  // The absolute HID device covers the primary only. Share a single cursor
  // history across the two independent Qt windows, in guest pixel space.
  void sendDesktopPointer(bool right, QSize panel, float x, float y, quint32 buttons);
  void forgetDesktopPointer() { trackedPanel_ = {}; }
  void sendWheel(float vertical, float horizontal = 0);
  // Both displays of one desktop share the user's explicit release.
  bool captureWanted() const { return captureWanted_; }
  void setCaptureWanted(bool value) { captureWanted_ = value; }
  bool supportsRelative() const { return relative_ && connected(); }
  bool useHostMotion() const { return hostMotion_ && supportsRelative(); }
  void sendRelative(float dx, float dy, quint32 buttons);

 signals:
  void frame(const QImage& image, quint32 sequence, bool secondary);
  // Direct connection in the GUI thread. The view copies the patch before read() resumes.
  void patch(QSize canvas, QRect area, QByteArrayView bytes, bool secondary);
  // Direct connection in the GUI thread. Pointer into shared-memory slot valid until consumedSeq >= seq or shmReset.
  void shmPatch(QSize canvas, QRect area, const uchar* bytes, qsizetype size, quint32 seq, quint32* consumedSeq);
  void shmReset();
  void batchComplete();
  void power(bool on, quint32 refreshHz);
  void relativeAvailable();
  void connectedChanged(bool connected);

 private:
  void resetInput();
  void unmapShm();
  bool beginMessage();
  void read();
  void send(const quint32 words[5]);

  bool captureWanted_ = false;
  QTcpSocket socket_;
  QTimer retry_;
  // One shared receive buffer plus one displayed image per panel.
  // A partially received picture never touches the image on display.
  QImage receiving_, displayed_[2];
  QByteArray patchBytes_;
  QRect area_;
  qsizetype payloadSize_ = 0, payloadRead_ = 0;
  quint32 sequence_ = 0;
  quint16 port_ = 0;
  bool wanted_ = false;
  bool native_ = false, directImages_ = false, negotiated_ = false;
  bool queriedRelative_ = false, relative_ = false, hostMotion_ = false;
  bool dual_ = false, secondary_ = false, pixelMotion_ = false;
  bool queriedShm_ = false;
  quint8* shmBase_ = nullptr;
  size_t shmSize_ = 0;
  quint32 shmSlotBytes_ = 0;
  QSize trackedPanel_;
  QPoint trackedCursor_;
  void sendDelta(float dx, float dy, quint32 buttons, bool inPixels);
  QSize canvas_[2];
};
