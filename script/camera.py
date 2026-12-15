"""The camera tab: live view over the camera's /live WebSocket, Record / Stop, and downloading recordings.

The camera sends one JSON "meta" message, an fMP4 init segment, then one H.264 frame per fMP4 fragment.
The Qt web view cannot play H.264, so the frames are cut out of the fragments and decoded here with PyAV.

    python3 script/camera.py --selftest [host:port]   # decode a few live frames from a camera (or the fake one)
"""
import json
from functools import partial
import struct
import sys
from pathlib import Path

import av
import numpy as np
from PyQt5.QtCore import QByteArray, QPointF, QRectF, QSettings, Qt, QTimer, QUrl, pyqtSignal
from PyQt5.QtGui import QColor, QImage, QPainter
from PyQt5.QtNetwork import QNetworkAccessManager, QNetworkRequest
from PyQt5.QtWebSockets import QWebSocket
from PyQt5.QtWidgets import QHBoxLayout, QLabel, QLineEdit, QListWidget, QListWidgetItem, QPushButton, QVBoxLayout, QWidget

START_CODE = b"\x00\x00\x00\x01"


def box(data, name, start=0):
    """Payload of the first box called name at the top level of data, or None."""
    i = start
    while i + 8 <= len(data):
        size, kind = struct.unpack(">I4s", data[i:i + 8])
        if size < 8 or i + size > len(data):  # 0 (to the end) and 64-bit sizes do not occur in the camera's output
            return None
        if kind == name:
            return data[i + 8:i + size]
        i += size
    return None


class H264Feed:
    """init() with the init segment, then frames() with each fragment: decoded BGR pictures."""

    def __init__(self):
        self.codec = None
        self.nal_len = 4
        self.params = b""

    def init(self, segment):
        i = bytes(segment).find(b"avcC")
        if i < 0:
            raise ValueError("no avcC box in the init segment")
        c = bytes(segment)[i + 4:]
        self.nal_len = (c[4] & 3) + 1
        sets, p = [], 6
        for count in (c[5] & 31, None):
            if count is None:
                count, p = c[p], p + 1
            for _ in range(count):
                n = struct.unpack(">H", c[p:p + 2])[0]
                sets.append(c[p + 2:p + 2 + n])
                p += 2 + n
        self.codec = av.CodecContext.create("h264", "r")
        self.params = b"".join(START_CODE + s for s in sets)  # SPS and PPS go in front of every frame: harmless, and a keyframe needs them

    def frames(self, fragment):
        if self.codec is None:
            return []
        data = bytes(fragment)
        mdat = box(data, b"mdat")
        if mdat is None:
            return []
        out, i = [self.params], 0
        while i + self.nal_len <= len(mdat):
            n = int.from_bytes(mdat[i:i + self.nal_len], "big")
            out.append(START_CODE + mdat[i + self.nal_len:i + self.nal_len + n])
            i += self.nal_len + n
        return [f.to_ndarray(format="bgr24").copy() for f in self.codec.decode(av.Packet(b"".join(out)))]  # copy: the array may view the frame


class LiveImage(QWidget):
    """The newest frame, centred, with the camera's own aspect."""

    def __init__(self):
        super().__init__()
        self.image = None
        self.note = "Connecting to the camera..."
        self.setMinimumSize(320, 240)

    def show_frame(self, bgr):
        bgr = np.ascontiguousarray(bgr)
        h, w = bgr.shape[:2]
        self.image = QImage(bgr.data, w, h, 3 * w, QImage.Format_BGR888).copy()  # copy: bgr is freed after this call
        self.update()

    def paintEvent(self, _):
        p = QPainter(self)
        p.fillRect(self.rect(), QColor("#000"))
        if self.image:
            s = min(self.width() / self.image.width(), self.height() / self.image.height())
            w, h = self.image.width() * s, self.image.height() * s
            p.drawImage(QRectF((self.width() - w) / 2, (self.height() - h) / 2, w, h), self.image)
        else:
            p.setPen(QColor("#aaa"))
            p.drawText(self.rect(), Qt.AlignCenter, self.note)


class CameraPanel(QWidget):
    """Live view, Record / Stop and the camera's recordings. downloaded(path) fires when a clip is saved."""

    downloaded = pyqtSignal(str)

    def __init__(self, raw_dir):
        super().__init__()
        self.raw_dir = Path(raw_dir)
        self.feed = H264Feed()
        self.socket = None
        self.net = QNetworkAccessManager(self)
        self.recording = False
        self.downloading = None
        settings = QSettings("eyes", "pupil-tracker")
        self.host = QLineEdit(settings.value("camera_host", "192.168.4.1"))
        self.host.setToolTip("host or host:port of the camera. Join its wifi (EYES-CAM) or the same network first.")
        self.connect_button = QPushButton("Connect")
        self.image = LiveImage()
        self.record = QPushButton("●  Record")
        self.record.setObjectName("record")
        self.status = QLabel()
        self.sessions = QListWidget()
        self.sessions.setFocusPolicy(Qt.NoFocus)
        self.download = QPushButton("Download and open")
        top = QHBoxLayout()
        for w in (QLabel("Camera"), self.host, self.connect_button):
            top.addWidget(w, 1 if w is self.host else 0)
        side = QVBoxLayout()
        side.addWidget(self.record)
        side.addWidget(self.status)
        side.addWidget(QLabel("Recordings on the camera"))
        side.addWidget(self.sessions, 1)
        side.addWidget(self.download)
        body = QHBoxLayout()
        body.addWidget(self.image, 1)
        column = QWidget()
        column.setFixedWidth(340)
        column.setLayout(side)
        body.addWidget(column)
        layout = QVBoxLayout(self)
        layout.addLayout(top)
        layout.addLayout(body, 1)
        self.poll = QTimer(self)
        self.poll.setInterval(2000)
        self.poll.timeout.connect(self.refresh)
        self.retry = QTimer(self)
        self.retry.setSingleShot(True)
        self.retry.timeout.connect(self.open_live)
        self.connect_button.clicked.connect(self.start)
        self.host.returnPressed.connect(self.start)
        self.record.clicked.connect(self.toggle_record)
        self.download.clicked.connect(self.start_download)

    # -- connection --------------------------------------------------------------
    def base(self):
        return "http://" + self.host.text().strip().rstrip("/")

    def start(self):
        QSettings("eyes", "pupil-tracker").setValue("camera_host", self.host.text().strip())
        self.poll.start()
        self.open_live()
        self.refresh()

    def stop(self):
        """Leave the tab: free the camera's viewer slot (it serves 3)."""
        self.poll.stop()
        self.retry.stop()
        self.close_live()

    def close_live(self):
        if self.socket:
            self.socket.disconnected.disconnect()
            self.socket.abort()
            self.socket.deleteLater()
            self.socket = None

    def open_live(self):
        self.close_live()
        self.feed = H264Feed()
        self.socket = QWebSocket()
        self.socket.binaryMessageReceived.connect(self.on_binary)
        self.socket.textMessageReceived.connect(self.on_text)
        self.socket.disconnected.connect(self.lost)
        self.socket.open(QUrl("ws://" + self.host.text().strip() + "/live"))

    def lost(self):
        self.image.image = None
        self.image.note = "No picture. Is the computer on the camera's network?"
        self.image.update()
        self.retry.start(2000)

    def on_text(self, text):
        try:
            meta = json.loads(text)
        except ValueError:
            return
        if meta.get("type") == "meta":
            self.feed = H264Feed()  # the next binary message is a new init segment

    def on_binary(self, data):
        try:
            if self.feed.codec is None:
                self.feed.init(data)
            else:
                for frame in self.feed.frames(data):
                    self.image.show_frame(frame)
        except (ValueError, av.error.FFmpegError, IndexError, struct.error) as error:
            self.image.note = f"Cannot decode the live picture: {error}"
            self.feed = H264Feed()  # restart at the next init segment and keyframe

    # -- the camera's HTTP API ---------------------------------------------------
    def call(self, method, path, done=None):
        request = QNetworkRequest(QUrl(self.base() + path))
        reply = self.net.get(request) if method == "GET" else self.net.post(request, QByteArray())
        reply.finished.connect(partial(self.answered, reply, done))
        return reply

    def answered(self, reply, done):
        body = bytes(reply.readAll())
        status = reply.attribute(QNetworkRequest.HttpStatusCodeAttribute)
        reply.deleteLater()
        if done:
            done(status, body)

    def refresh(self):
        self.call("GET", "/api/status", self.on_status)
        self.call("GET", "/api/sessions", self.on_sessions)

    def on_status(self, status, body):
        if status != 200:
            self.status.setText("camera not reachable")
            return
        s = json.loads(body)
        self.recording = s["recording"]
        self.record.setText("■  Stop" if self.recording else "●  Record")
        self.record.setProperty("busy", self.recording)
        self.record.style().unpolish(self.record)
        self.record.style().polish(self.record)
        left = s["free_bytes"] / 1e9
        self.status.setText(f"{'REC ' + str(s['rec_ms'] // 1000) + ' s' if self.recording else 'idle'}  |  {s['fps']:.0f} fps  |  {left:.1f} GB free")

    def on_sessions(self, status, body):
        if status != 200:
            return
        keep = self.sessions.currentItem().data(Qt.UserRole) if self.sessions.currentItem() else None
        self.sessions.clear()
        for s in json.loads(body):
            item = QListWidgetItem(f"{s['id']}\n{s['duration_ms'] / 1000:.0f} s  {s['bytes'] / 1e6:.1f} MB" + ("  recording" if s["recording"] else ""))
            item.setData(Qt.UserRole, s["id"])
            self.sessions.addItem(item)
            if s["id"] == keep:
                self.sessions.setCurrentItem(item)

    def toggle_record(self):
        self.call("POST", "/api/record/stop" if self.recording else "/api/record/start",
                  lambda status, body: (self.status.setText(f"cannot do that: {body.decode(errors='replace')}") if status != 200 else None, self.refresh()))

    # -- download ----------------------------------------------------------------
    def start_download(self):
        item = self.sessions.currentItem()
        if not item or self.downloading:
            return
        name = item.data(Qt.UserRole) + ".mp4"
        self.raw_dir.mkdir(parents=True, exist_ok=True)
        target = self.raw_dir / name
        part = target.with_name(name + ".part")
        out = part.open("wb")
        reply = self.net.get(QNetworkRequest(QUrl(f"{self.base()}/files/{name}?dl=1")))
        self.downloading = reply
        self.download.setEnabled(False)
        reply.readyRead.connect(lambda: out.write(bytes(reply.readAll())))
        reply.downloadProgress.connect(lambda got, total: self.status.setText(f"downloading {got / 1e6:.1f} / {total / 1e6:.1f} MB"))

        def finished():
            out.write(bytes(reply.readAll()))
            out.close()
            ok = reply.attribute(QNetworkRequest.HttpStatusCodeAttribute) == 200 and not reply.error()
            reply.deleteLater()
            self.downloading = None
            self.download.setEnabled(True)
            if ok:
                part.replace(target)
                self.downloaded.emit(str(target))
            else:
                part.unlink(missing_ok=True)
                self.status.setText("download failed (a session that is still recording cannot be downloaded)")
        reply.finished.connect(finished)


def selftest(host="127.0.0.1:8080"):
    import os
    os.environ["QT_QPA_PLATFORM"] = "offscreen"
    from PyQt5.QtWidgets import QApplication
    import tempfile
    app = QApplication.instance() or QApplication(sys.argv[:1])
    with tempfile.TemporaryDirectory() as tmp:
        panel = CameraPanel(tmp)
        panel.host.setText(host)
        got = []
        original = panel.image.show_frame
        panel.image.show_frame = lambda f: (got.append(f.shape), original(f))
        panel.start()
        deadline = QTimer()
        deadline.setSingleShot(True)
        deadline.timeout.connect(app.quit)
        deadline.start(4000)
        app.exec_()
        assert len(got) > 20 and got[0][2] == 3, f"only {len(got)} frames"
        shape = got[0]
        # record 2 s, stop, download, check the clip opens
        panel.call("POST", "/api/record/start")
        QTimer.singleShot(2500, lambda: panel.call("POST", "/api/record/stop"))
        QTimer.singleShot(4500, panel.refresh)
        QTimer.singleShot(5500, app.quit)
        app.exec_()
        assert panel.sessions.count() >= 1, "no recording listed"
        panel.sessions.setCurrentRow(0)
        saved = []
        panel.downloaded.connect(saved.append)
        panel.downloaded.connect(lambda _: app.quit())
        QTimer.singleShot(8000, app.quit)
        panel.start_download()
        app.exec_()
        assert saved and Path(saved[0]).stat().st_size > 1000, "download failed"
        import cv2
        cap = cv2.VideoCapture(saved[0])
        ok, frame = cap.read()
        assert ok and frame.shape[:2] == shape[:2], "clip does not open"
        panel.stop()
    print(f"selftest ok: {len(got)} live frames {shape[1]}x{shape[0]}, clip downloaded and opened")


if __name__ == "__main__":
    selftest(*(sys.argv[2:3]))
