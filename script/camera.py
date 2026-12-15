"""The camera tab: live view over the camera's /live WebSocket, Record / Stop, and downloading recordings.

The camera sends one JSON "meta" message, an fMP4 init segment, then one H.264 frame per fMP4 fragment.
The Qt web view cannot play H.264, so the frames are cut out of the fragments and decoded here with PyAV.

    python3 script/camera.py --selftest [host:port]   # decode a few live frames from a camera (or the fake one)
"""
import json
from functools import partial
import struct
import sys
from datetime import datetime
from pathlib import Path

import av
import numpy as np
from PyQt5.QtCore import QByteArray, QPointF, QRectF, QSettings, Qt, QTimer, QUrl, pyqtSignal
from PyQt5.QtGui import QColor, QImage, QPainter, QPen
from PyQt5.QtNetwork import QNetworkAccessManager, QNetworkRequest
from PyQt5.QtWebSockets import QWebSocket
from PyQt5.QtWidgets import (QFrame, QGridLayout, QHBoxLayout, QLabel, QListWidget, QListWidgetItem, QMessageBox, QProgressBar,
                             QPushButton, QVBoxLayout, QWidget)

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
    """The viewfinder: the newest frame, centred, with the camera's own aspect, a recording tally and a Grid button."""

    def __init__(self):
        super().__init__()
        self.image = None
        self.note = "Connecting to the camera..."
        self.tally = None  # "00:00:12" while recording
        self.size = self.fps = ""
        self.setMinimumSize(320, 240)
        self.grid = QPushButton("Grid", self)
        self.grid.setObjectName("vf")
        self.grid.setCheckable(True)
        self.grid.setFocusPolicy(Qt.NoFocus)
        self.grid.toggled.connect(self.update)

    def resizeEvent(self, _):
        self.grid.adjustSize()
        self.grid.move(self.width() - self.grid.width() - 12, 12)

    def show_frame(self, bgr):
        bgr = np.ascontiguousarray(bgr)
        h, w = bgr.shape[:2]
        self.image = QImage(bgr.data, w, h, 3 * w, QImage.Format_BGR888).copy()  # copy: bgr is freed after this call
        self.size = f"{w}\u00d7{h}"
        self.update()

    def paintEvent(self, _):
        p = QPainter(self)
        p.setRenderHint(QPainter.Antialiasing)
        p.fillRect(self.rect(), QColor("#0E1214"))
        ink = QColor("#F2F4F3")
        if self.image:
            s = min(self.width() / self.image.width(), self.height() / self.image.height())
            w, h = self.image.width() * s, self.image.height() * s
            area = QRectF((self.width() - w) / 2, (self.height() - h) / 2, w, h)
            p.drawImage(area, self.image)
            if self.grid.isChecked():
                p.setPen(QPen(QColor(255, 255, 255, 90), 1))
                for k in (1, 2):
                    p.drawLine(QPointF(area.left() + w * k / 3, area.top()), QPointF(area.left() + w * k / 3, area.bottom()))
                    p.drawLine(QPointF(area.left(), area.top() + h * k / 3), QPointF(area.right(), area.top() + h * k / 3))
        else:
            p.setPen(QColor("#9AA3A7"))
            p.drawText(self.rect(), Qt.AlignCenter, self.note)
        if self.tally:
            p.setBrush(QColor("#F0483C"))
            p.setPen(Qt.NoPen)
            p.drawEllipse(QPointF(24, 24), 5, 5)
            p.setPen(ink)
            p.drawText(QRectF(36, 12, 160, 24), Qt.AlignLeft | Qt.AlignVCenter, self.tally)
        p.setPen(ink)
        p.drawText(QRectF(12, self.height() - 32, self.width() - 24, 24), Qt.AlignLeft | Qt.AlignVCenter, f"{self.size}  {self.fps}" if self.image else "")


def panel(*rows):
    """A rounded card like the tracker's side column (styled by the window's style sheet)."""
    box = QFrame()
    box.setObjectName("panel")
    column = QVBoxLayout(box)
    column.setContentsMargins(16, 14, 16, 14)
    column.setSpacing(8)
    for row in rows:
        if isinstance(row, str):
            heading = QLabel(row)
            heading.setObjectName("heading")
            column.addWidget(heading)
        elif isinstance(row, QWidget):
            column.addWidget(row, 1 if isinstance(row, QListWidget) else 0)
        else:
            column.addLayout(row)
    return box


def hms(seconds):
    return f"{seconds // 3600:02d}:{seconds // 60 % 60:02d}:{seconds % 60:02d}"


class CameraPanel(QWidget):
    """The camera page: live view, Record / Stop, storage and the camera's recordings (laid out like the camera's own web page).

    downloaded(path) fires when a recording is saved.
    """

    downloaded = pyqtSignal(str)

    def __init__(self, raw_dir):
        super().__init__()
        self.raw_dir = Path(raw_dir)
        self.feed = H264Feed()
        self.socket = None
        self.net = QNetworkAccessManager(self)
        self.recording = False
        self.downloading = None
        saved = QSettings("eyes", "pupil-tracker").value("camera_host", "")
        # the camera's own wifi (the C3 is 192.168.4.1), then the home network where it answers to its mDNS name
        self.hosts = list(dict.fromkeys(h for h in (saved, "192.168.4.1", "eyes-cam.local") if h))
        self.current = None  # the host that answered
        self.searching = QLabel()
        self.searching.setProperty("muted", True)
        self.image = LiveImage()
        self.record = QPushButton("\u25cf  Record")
        self.record.setObjectName("record")
        self.record.setMinimumWidth(150)  # else the layout squeezes the pill
        self.clock = QLabel("00:00:00")
        self.clock.setObjectName("clock")
        self.clock.setAlignment(Qt.AlignRight)
        self.clock.setStyleSheet("font-size: 22px;")  # the tracker's 8-digit clock is wider than the room left of the button
        self.sub = QLabel("Not recording")
        self.sub.setProperty("muted", True)
        self.sub.setAlignment(Qt.AlignRight)
        self.meter = QProgressBar()
        self.meter.setTextVisible(False)
        self.used = QLabel("\u2014")
        self.left = QLabel()
        self.left.setProperty("muted", True)
        self.facts = {name: QLabel("\u2014") for name in ("Video signal", "Clock", "Dropped during recording", "Live viewers")}
        self.sessions = QListWidget()
        self.sessions.setFocusPolicy(Qt.NoFocus)
        self.download = QPushButton("Download and open")
        self.delete = QPushButton("Delete")
        self.message = QLabel()
        self.message.setWordWrap(True)

        facts = QGridLayout()
        for row, (name, label) in enumerate(self.facts.items()):
            facts.addWidget(QLabel(name), row, 0)
            label.setAlignment(Qt.AlignRight)
            facts.addWidget(label, row, 1)
        stage = QVBoxLayout()
        stage.setSpacing(16)
        stage.addWidget(self.image, 1)
        stage.addWidget(panel("Camera status", facts))
        rec_row = QHBoxLayout()
        rec_row.addWidget(self.record, 0, Qt.AlignVCenter)
        rec_row.addStretch(1)
        times = QVBoxLayout()
        times.setSpacing(0)
        times.addWidget(self.clock)
        times.addWidget(self.sub)
        rec_row.addLayout(times)
        buttons = QHBoxLayout()
        buttons.addWidget(self.download, 1)
        buttons.addWidget(self.delete)
        side = QVBoxLayout()
        side.setSpacing(16)
        side.addWidget(panel(rec_row))
        side.addWidget(panel("Storage", self.meter, self.used, self.left))
        side.addWidget(panel("Recordings", self.sessions, buttons, self.message), 1)
        column = QWidget()
        column.setFixedWidth(340)
        column.setLayout(side)
        body = QHBoxLayout()
        body.setSpacing(16)
        body.addLayout(stage, 1)
        body.addWidget(column)
        layout = QVBoxLayout(self)
        layout.setContentsMargins(0, 0, 0, 0)
        layout.addWidget(self.searching)
        layout.addLayout(body, 1)
        self.poll = QTimer(self)
        self.poll.setInterval(2000)
        self.poll.timeout.connect(self.refresh)
        self.retry = QTimer(self)
        self.retry.setSingleShot(True)
        self.retry.timeout.connect(self.discover)
        self.record.clicked.connect(self.toggle_record)
        self.download.clicked.connect(self.start_download)
        self.delete.clicked.connect(self.delete_session)

    # -- connection --------------------------------------------------------------
    def base(self):
        return "http://" + self.current

    def start(self):
        self.poll.start()
        self.discover()

    def discover(self):
        """Ask every known address at once; the first that answers is the camera."""
        self.searching.setText("Looking for the camera (" + ", ".join(self.hosts) + ")...")
        self.asked = len(self.hosts)
        for host in self.hosts:
            request = QNetworkRequest(QUrl(f"http://{host}/api/status"))
            request.setTransferTimeout(2000)
            reply = self.net.get(request)
            reply.finished.connect(partial(self.found, reply, host))

    def found(self, reply, host):
        ok = reply.attribute(QNetworkRequest.HttpStatusCodeAttribute) == 200
        reply.deleteLater()
        self.asked -= 1
        if ok and self.current != host and not self.socket:
            self.current = host
            QSettings("eyes", "pupil-tracker").setValue("camera_host", host)
            self.searching.setText(f"Camera at {host}")
            self.open_live()
            self.refresh()
        elif not ok and self.asked == 0 and not self.socket:
            self.retry.start(1000)

    def stop(self):
        """Leave the tab: free the camera's viewer slot (it serves 3)."""
        self.poll.stop()
        self.retry.stop()
        self.close_live()

    def close_live(self):
        socket, self.socket = self.socket, None
        if socket:
            try:
                socket.disconnected.disconnect()
                socket.abort()
                socket.deleteLater()
            except RuntimeError:  # Qt already deleted it (the window is closing)
                pass

    def open_live(self):
        self.close_live()
        self.feed = H264Feed()
        self.socket = QWebSocket()
        self.socket.binaryMessageReceived.connect(self.on_binary)
        self.socket.textMessageReceived.connect(self.on_text)
        self.socket.disconnected.connect(self.lost)
        self.socket.open(QUrl("ws://" + self.current + "/live"))

    def lost(self):
        self.image.image = None
        self.image.note = "No picture. Is the computer on the camera's network?"
        self.image.update()
        self.close_live()
        self.current = None  # the camera may have come back on another address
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
        if not self.current:
            return
        self.call("GET", "/api/status", self.on_status)
        self.call("GET", "/api/sessions", self.on_sessions)

    def on_status(self, status, body):
        if status != 200:
            self.facts["Video signal"].setText("no connection")
            return
        s = json.loads(body)
        self.recording = s["recording"]
        self.record.setText("\u25a0  Stop" if self.recording else "\u25cf  Record")
        self.record.setProperty("busy", self.recording)
        self.record.style().unpolish(self.record)
        self.record.style().polish(self.record)
        seconds = s["rec_ms"] // 1000
        self.clock.setText(hms(seconds))
        self.sub.setText(f"Part {s['part']}" if self.recording else {"disk_full": "Stopped: card full", "quota": "Stopped: limit reached"}.get(s["stop_reason"], "Not recording"))
        self.image.tally = hms(seconds) if self.recording else None
        self.image.update()
        cap = s["cap_bytes"] or (s["used_bytes"] + s["free_bytes"])
        self.meter.setValue(round(1000 * s["used_bytes"] / cap) if cap else 0)
        self.meter.setMaximum(1000)
        self.used.setText(f"{s['used_bytes'] / 1e9:.1f} GB of recordings")
        self.left.setText(f"{s['free_bytes'] / 1e9:.1f} GB free")
        self.facts["Video signal"].setText("OK" if s["rtsp_connected"] else "none")
        self.facts["Clock"].setText("set" if s["clock_set"] else "not set")
        self.facts["Dropped during recording"].setText(str(s["gaps"]))
        self.facts["Live viewers"].setText(str(s["live_clients"]))
        self.image.fps = f"{s['fps']:.0f} fps"

    def on_sessions(self, status, body):
        if status != 200:
            return
        keep = self.sessions.currentItem().data(Qt.UserRole) if self.sessions.currentItem() else None
        self.sessions.clear()
        for s in json.loads(body):
            when = datetime.fromtimestamp(s["start_ms"] / 1000).strftime("%d %b %H:%M") if s["start_ms"] > 0 else s["id"]
            item = QListWidgetItem(f"{when}\n{s['duration_ms'] / 1000:.0f} s  {s['bytes'] / 1e6:.1f} MB" + ("  recording" if s["recording"] else ""))
            item.setData(Qt.UserRole, s["id"])
            item.setToolTip(s["id"])
            self.sessions.addItem(item)
            if s["id"] == keep:
                self.sessions.setCurrentItem(item)

    def delete_session(self):
        item = self.sessions.currentItem()
        if not item:
            return
        name = item.data(Qt.UserRole)
        if QMessageBox.question(self, "Delete", f"Delete {name} from the camera? This cannot be undone.") != QMessageBox.Yes:
            return
        reply = self.net.deleteResource(QNetworkRequest(QUrl(f"{self.base()}/api/sessions/{name}")))
        reply.finished.connect(partial(self.answered, reply, lambda status, body: (self.say("cannot delete a session that is recording") if status == 409 else None, self.refresh())))

    def say(self, text):
        self.message.setText(text)

    def toggle_record(self):
        self.call("POST", "/api/record/stop" if self.recording else "/api/record/start",
                  lambda status, body: (self.message.setText(f"cannot do that: {body.decode(errors='replace')}") if status != 200 else None, self.refresh()))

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
        reply.downloadProgress.connect(lambda got, total: self.message.setText(f"downloading {got / 1e6:.1f} / {total / 1e6:.1f} MB"))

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
                self.message.setText("download failed (a session that is still recording cannot be downloaded)")
        reply.finished.connect(finished)


def selftest(host="127.0.0.1:8080"):
    import os
    os.environ["QT_QPA_PLATFORM"] = "offscreen"
    from PyQt5.QtWidgets import QApplication
    import tempfile
    app = QApplication.instance() or QApplication(sys.argv[:1])
    with tempfile.TemporaryDirectory() as tmp:
        panel = CameraPanel(tmp)
        panel.hosts = [host]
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
