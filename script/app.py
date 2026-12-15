#!/usr/bin/env python3
"""Desktop window for track_pupil.py.

    python3 script/app.py [video]
    python3 script/app.py --selftest      # headless

Drag on the picture to set the ROI, click to set the eye centre (0, 0). Space plays, Left/Right step one frame, click the graph to seek.
"""
import math
import multiprocessing
import os
import re
import shutil
import sys
import tempfile
import time
from datetime import datetime
from pathlib import Path

import cv2
import numpy as np
from PyQt5.QtCore import QPointF, QRect, QRectF, QSettings, Qt, QThread, QTimer, QUrl, pyqtSignal
from PyQt5.QtGui import QColor, QDesktopServices, QFont, QFontDatabase, QImage, QKeySequence, QPainter, QPen, QPolygonF
from PyQt5.QtWidgets import (QApplication, QButtonGroup, QFileDialog, QFrame, QListWidget, QListWidgetItem, QHBoxLayout, QLabel, QProgressBar,
                             QPushButton, QShortcut, QStackedWidget, QVBoxLayout, QWidget)

import track_pupil as tp

try:
    import camera  # needs av and QtWebSockets; without them the app is just the tracker
except ImportError:
    camera = None

# opencv-python points Qt at its own plugins, which then fail to load next to PyQt5
os.environ.pop("QT_QPA_PLATFORM_PLUGIN_PATH", None)

# Same tokens as the camera's web page (firmware/luckfox/camd/web/index.html).
THEMES = {
    "light": {"base": "#E6E9E8", "surface": "#F6F7F6", "ink": "#1D2225", "muted": "#586166", "line": "#C6CCCA",
              "tally": "#C9281D", "tally_ink": "#FFFFFF", "focus": "#1F5FD1", "warn": "#8F5B0A"},
    "dark": {"base": "#161B1D", "surface": "#1F2528", "ink": "#E5E9E7", "muted": "#9AA3A7", "line": "#343D41",
             "tally": "#F0483C", "tally_ink": "#1A0503", "focus": "#7FA8FF", "warn": "#E7AE52"},
}
THEME = dict(THEMES["dark"])  # the active one, changed in place by Window.apply_theme
# The viewfinder is dark in both themes, so the overlay colours do not change.
VF, VF_INK, VF_OK, VF_TALLY, VF_WARN = "#0E1214", "#F2F4F3", "#63C08A", "#F0483C", "#E7AE52"
OUTLIER = "#E4679F"  # rejected detections: unlike the trail, the same on the picture and the graph
ASSETS = Path(__file__).resolve().parent / "assets"


def style_sheet(t):
    return f"""
QWidget {{ background: {t['base']}; color: {t['ink']}; font-family: "JetBrains Mono", monospace; font-size: 13px; }}
QFrame#panel, QFrame#panel QWidget {{ background: {t['surface']}; }}
QFrame#panel {{ border-radius: 8px; }}
QLabel#title {{ font-size: 18px; font-weight: bold; }}
QLabel#heading {{ font-weight: bold; }}
QLabel#clock {{ font-size: 34px; font-weight: bold; }}
QFrame#panel QLabel[muted="true"], QLabel[muted="true"] {{ color: {t['muted']}; font-size: 12px; }}
QPushButton, QFrame#panel QPushButton {{ background: {t['base']}; border: 1px solid {t['base']};
    border-radius: 6px; padding: 6px 12px; min-height: 18px; }}
QPushButton:hover, QFrame#panel QPushButton:hover {{ border-color: {t['muted']}; }}
QPushButton:focus, QFrame#panel QPushButton:focus {{ border-color: {t['focus']}; }}
QPushButton:disabled, QFrame#panel QPushButton:disabled {{ color: {t['line']}; }}
QPushButton#theme {{ background: {t['surface']}; border: 1px solid {t['line']}; border-radius: 17px;
    min-width: 20px; max-width: 20px; min-height: 20px; max-height: 20px; padding: 6px; }}
QFrame#panel QPushButton#record {{ background: transparent; border: 2px solid {t['tally']}; border-radius: 26px;
    min-height: 48px; padding: 0 20px; font-size: 18px; font-weight: bold; }}
QFrame#panel QPushButton#record[busy="true"] {{ background: {t['tally']}; color: {t['tally_ink']}; }}
QFrame#panel QPushButton#record:disabled {{ border-color: {t['line']}; color: {t['muted']}; }}
QPushButton#vf {{ background: rgba(0, 0, 0, 115); color: {VF_INK}; border: 1px solid rgba(255, 255, 255, 64);
    border-radius: 6px; padding: 3px 10px; min-height: 16px; font-size: 12px; }}
QPushButton#vf:checked {{ background: rgba(255, 255, 255, 217); color: #111111; }}
QPushButton#vf:disabled {{ color: rgba(255, 255, 255, 90); }}
QPushButton#vf:checked:disabled {{ background: rgba(255, 255, 255, 110); color: #111111; }}
QFrame#seg {{ background: {t['base']}; border-radius: 8px; }}
QFrame#seg QPushButton {{ background: transparent; border: none; border-radius: 6px; padding: 4px 10px;
    color: {t['muted']}; }}
QFrame#seg QPushButton:hover {{ color: {t['ink']}; }}
QFrame#seg QPushButton:checked {{ background: {t['ink']}; color: {t['surface']}; font-weight: bold; }}
QFrame#seg QPushButton:checked:disabled {{ background: {t['line']}; color: {t['muted']}; }}
QListWidget {{ background: {t['surface']}; border: none; outline: none; }}
QListWidget::item {{ padding: 8px 6px; border-radius: 6px; }}
QListWidget::item:selected {{ background: {t['base']}; color: {t['ink']}; }}
QListWidget::item:hover {{ background: {t['base']}; }}
QProgressBar {{ background: {t['line']}; border: none; border-radius: 5px; min-height: 10px; max-height: 10px; }}
QProgressBar::chunk {{ background: {t['ink']}; border-radius: 5px; }}
"""


def clock_text(seconds):
    return "{:02d}:{:02d}:{:02d}".format(int(seconds) // 3600, int(seconds) // 60 % 60, int(seconds) % 60)


def clip_label(path):
    """camd names clips NNNNN_YYYYMMDD-HHMMSS; show those as a date like the camera page does."""
    match = re.fullmatch(r"\d+_(\d{8}-\d{6})", path.stem)
    if not match:
        return path.stem
    try:
        return datetime.strptime(match.group(1), "%Y%m%d-%H%M%S").strftime("%d %b %H:%M")
    except ValueError:
        return path.stem


def to_qimage(bgr):
    h, w = bgr.shape[:2]
    return QImage(bgr.data, w, h, 3 * w, QImage.Format_BGR888).copy()


def fit(size_w, size_h, box):
    """Largest rect with the aspect of size_w x size_h, centred in box."""
    scale = min(box.width() / size_w, box.height() / size_h)
    w, h = size_w * scale, size_h * scale
    return QRectF(box.x() + (box.width() - w) / 2, box.y() + (box.height() - h) / 2, w, h)


SIDE = 340  # width of the right column, as on the camera page


def nice_step(span, count):
    """A 1, 2 or 5 step (times a power of ten) giving at most about `count` intervals."""
    raw = span / count
    magnitude = 10 ** math.floor(math.log10(raw))
    return next(m * magnitude for m in (1, 2, 5, 10) if m * magnitude >= raw)


class Segmented(QFrame):
    """A few choices side by side, one selected."""

    changed = pyqtSignal()

    def __init__(self, options, current=0):
        super().__init__()
        self.setObjectName("seg")
        row = QHBoxLayout(self)
        row.setContentsMargins(2, 2, 2, 2)
        row.setSpacing(2)
        self.group = QButtonGroup(self)
        self.options = [data for _, data in options]
        for i, (label, _) in enumerate(options):
            button = QPushButton(label)
            button.setCheckable(True)
            button.setFocusPolicy(Qt.NoFocus)  # Space and arrows stay with playback
            button.setCursor(Qt.PointingHandCursor)
            button.setChecked(i == current)
            button.toggled.connect(lambda on: on and self.changed.emit())
            self.group.addButton(button, i)
            row.addWidget(button, 1)

    def currentData(self):
        return self.options[self.group.checkedId()]

    def setCurrentIndex(self, index):
        self.group.button(index).setChecked(True)


class VideoView(QWidget):
    """The frame with ROI and tracking overlay. Dragging sets a new ROI."""

    roi_drawn = pyqtSignal(tuple)
    center_picked = pyqtSignal(tuple)

    def __init__(self):
        super().__init__()
        self.setMinimumSize(560, 315)
        self.setCursor(Qt.CrossCursor)
        self.image = self.roi = self.result = self.center = None
        self.index = 0
        self.drag = None
        self.busy = False
        self.trail = True  # draw the recent path
        self.fps = 30.0
        self.rate = 0.0  # frames tracked per second, measured while tracking
        self.buttons = QWidget(self)  # filled by the window, sits top right like the camera's "Grid"
        self.buttons.setObjectName("vfbar")
        self.buttons.setStyleSheet("QWidget#vfbar { background: transparent; }")  # not its buttons
        self.buttons.setCursor(Qt.ArrowCursor)

    def resizeEvent(self, _):
        self.place_buttons()

    def place_buttons(self):
        self.buttons.adjustSize()
        self.buttons.move(self.width() - self.buttons.width() - 10, 10)

    def overlay_text(self, p):
        """Drawn in window pixels, on top of the picture."""
        p.resetTransform()
        small = QFont(self.font())
        small.setPixelSize(12)
        p.setFont(small)
        if self.busy:
            p.setPen(QPen(QColor(VF_TALLY), 5))
            p.drawRoundedRect(QRectF(self.rect()).adjusted(2.5, 2.5, -2.5, -2.5), 6, 6)
            badge = QRectF(12, 12, 150, 22)
            p.setPen(Qt.NoPen)
            p.setBrush(QColor(VF_TALLY))
            p.drawRoundedRect(badge, 4, 4)
            p.setBrush(Qt.NoBrush)
            p.setPen(QColor("#1A0503"))
            p.drawText(badge, Qt.AlignCenter, f"\u25cf TRACK {clock_text(self.index / self.fps)}")
        area = QRectF(self.rect()).adjusted(12, 0, -12, -8)
        p.setPen(QColor(VF_INK))
        info = f"{self.image.width()}\u00d7{self.image.height()}  video {self.fps:.0f} fps"
        if self.busy and self.rate:
            info += f"  tracking {self.rate:.0f} fps"
        p.drawText(area, Qt.AlignLeft | Qt.AlignBottom, info)
        p.drawText(area, Qt.AlignRight | Qt.AlignBottom, f"frame {self.index + 1}")

    def target(self):
        return fit(self.image.width(), self.image.height(), self.rect())

    def to_frame(self, point):
        t = self.target()
        x = (point.x() - t.x()) * self.image.width() / t.width()
        y = (point.y() - t.y()) * self.image.height() / t.height()
        return (int(min(max(x, 0), self.image.width())), int(min(max(y, 0), self.image.height())))

    def mousePressEvent(self, event):
        if (self.image and not self.busy and event.button() == Qt.LeftButton
                and self.target().contains(event.pos())):
            self.drag = [self.to_frame(event.pos())] * 2

    def mouseMoveEvent(self, event):
        if self.drag:
            self.drag[1] = self.to_frame(event.pos())
            self.update()

    def mouseReleaseEvent(self, event):
        if not self.drag:
            return
        (x0, y0), (x1, y1) = self.drag
        self.drag = None
        if abs(x1 - x0) <= 4 and abs(y1 - y0) <= 4:  # a click: the eye centre
            self.center_picked.emit((x0, y0))
        else:  # set_roi explains why a flat box is refused
            self.roi_drawn.emit((min(x0, x1), min(y0, y1), abs(x1 - x0), abs(y1 - y0)))
        self.update()

    def paintEvent(self, _):
        p = QPainter(self)
        p.setRenderHint(QPainter.Antialiasing)
        p.setPen(Qt.NoPen)
        p.setBrush(QColor(VF))
        p.drawRoundedRect(self.rect(), 6, 6)
        p.setBrush(Qt.NoBrush)
        if self.image is None:
            p.setPen(QColor(VF_INK))
            p.drawText(self.rect(), Qt.AlignCenter, "Open a video of the eye to start")
            return
        p.setRenderHints(QPainter.Antialiasing | QPainter.SmoothPixmapTransform)
        t = self.target()
        p.drawImage(t, self.image)
        p.translate(t.topLeft())
        p.scale(t.width() / self.image.width(), t.height() / self.image.height())

        def pen(color, width=2):
            q = QPen(QColor(color), width)
            q.setCosmetic(True)  # same thickness at every window size
            return q

        roi = self.roi
        if self.drag:
            (x0, y0), (x1, y1) = self.drag
            roi = (min(x0, x1), min(y0, y1), abs(x1 - x0), abs(y1 - y0))
        if roi:
            p.setPen(pen(VF_INK, 1))
            p.drawRect(QRect(*roi))
        if self.center:  # the (0, 0) of the graph
            cx, cy = self.center
            arm = self.image.width() / 60
            p.setPen(pen(VF_INK, 1))
            p.drawLine(QPointF(cx - arm, cy), QPointF(cx + arm, cy))
            p.drawLine(QPointF(cx, cy - arm), QPointF(cx, cy + arm))
            p.drawText(QPointF(cx + 4, cy - 4), "0,0")
        r, i = self.result, self.index
        if not r or i >= r["frames"] or self.drag:
            self.overlay_text(p)
            return
        trail = r["path"][max(0, i - tp.TRAIL):i + 1] if self.trail else []
        p.setPen(pen(VF_WARN))
        for a, b in zip(trail, trail[1:]):
            if a and b:
                p.drawLine(QPointF(*a), QPointF(*b))
        hit = r["hits"][i]
        if hit:
            p.setPen(pen(VF_OK if r["statuses"][i] == "ok" else OUTLIER))
            p.drawEllipse(QPointF(hit[0], hit[1]), hit[2], hit[2])
        if r["path"][i]:
            x, y = r["path"][i]
            arm = self.image.width() / 100
            p.setPen(pen(VF_TALLY))
            p.drawLine(QPointF(x - arm, y), QPointF(x + arm, y))
            p.drawLine(QPointF(x, y - arm), QPointF(x, y + arm))
        self.overlay_text(p)


class Timeline(QWidget):
    """Horizontal and vertical distance (px) against time. It is also the seek bar."""

    seek = pyqtSignal(int)
    LEFT = 112  # room for the name, the current value and the axis numbers

    def __init__(self):
        super().__init__()
        self.setFixedHeight(204)
        self.setCursor(Qt.PointingHandCursor)
        self.result = None
        self.index = self.frames = 0
        self.fps = 30.0

    def _seek_to(self, x):
        if self.frames > 1:
            share = (x - self.LEFT) / max(1, self.width() - self.LEFT - 8)
            self.seek.emit(round(min(max(share, 0), 1) * (self.frames - 1)))

    def mousePressEvent(self, event):
        self._seek_to(event.x())

    def mouseMoveEvent(self, event):
        self._seek_to(event.x())

    def paintEvent(self, _):
        p = QPainter(self)
        p.setRenderHint(QPainter.Antialiasing)
        width = max(1, self.width() - self.LEFT - 8)
        span = max(1, self.frames - 1)

        def at(i):
            return self.LEFT + i * width / span

        small = QFont(self.font())
        small.setPixelSize(11)
        base = p.font()
        grid = QColor(THEME["line"])
        axis_pen = QPen(QColor(THEME["muted"]), 1)
        right = self.LEFT + width
        total = self.frames / self.fps

        # time ticks, shared by both lanes
        times = []
        if self.frames > 1:
            every = nice_step(total, max(2, width // 80))
            times = [k * every for k in range(int(total / every) + 1)]

        def at_time(seconds):
            return at(min(seconds * self.fps, span))

        lanes = (QRectF(self.LEFT, 8, width, 72), QRectF(self.LEFT, 92, width, 72))
        for lane, name, color, column in zip(lanes, ("left (+)\nright (-)", "up (+)\ndown (-)"), (THEME["focus"], THEME["warn"]), (0, 1)):
            values = [float(v) if np.isfinite(v) else None for v in self.result["disp"][:, column]] if self.result else []
            seen = [v for v in values if v is not None]
            now = values[self.index] if self.index < len(values) else None
            p.setFont(base)
            p.setPen(QColor(color))
            label = name if now is None else f"{name}\n{now:+.0f}"
            p.drawText(QRectF(0, lane.y(), 68, lane.height()), Qt.AlignLeft | Qt.AlignVCenter, label)

            low, high = (min(seen + [0.0]), max(seen + [0.0])) if seen else (-1.0, 1.0)
            step = max(1, nice_step(max(high - low, 1), 3))
            low, high = math.floor(low / step) * step, math.ceil(high / step) * step
            high = max(high, low + step)
            scale = lane.height() / (high - low)

            def level(v):
                return lane.bottom() - (v - low) * scale

            p.setFont(small)
            for k in range(round((high - low) / step) + 1):
                v = low + k * step
                p.setPen(QPen(grid, 1))
                p.drawLine(QPointF(self.LEFT, level(v)), QPointF(right, level(v)))
                if seen:
                    p.setPen(axis_pen)
                    p.drawText(QRectF(66, level(v) - 7, self.LEFT - 72, 14), Qt.AlignRight | Qt.AlignVCenter,
                               f"{v:+.0f}" if v else "0")
            p.setPen(QPen(grid, 1))
            for seconds in times:
                p.drawLine(QPointF(at_time(seconds), lane.top()), QPointF(at_time(seconds), lane.bottom()))
            p.setPen(axis_pen)  # the axes: vertical at t = 0, horizontal at distance 0
            p.drawLine(QPointF(self.LEFT, lane.top()), QPointF(self.LEFT, lane.bottom()))
            p.drawLine(QPointF(self.LEFT, level(0)), QPointF(right, level(0)))

            p.setPen(QPen(QColor(color), 1.4))
            line = QPolygonF()
            for i, v in enumerate(values + [None]):
                if v is None:  # break the line where the eye was lost
                    if line.size() > 1:
                        p.drawPolyline(line)
                    line = QPolygonF()
                else:
                    line.append(QPointF(at(i), level(v)))
        if self.result:  # rejected and lost frames, under the traces
            for i, status in enumerate(self.result["statuses"]):
                if status != "ok":
                    p.fillRect(QRectF(at(i), 167, 2, 7), QColor(OUTLIER if status == "outlier" else THEME["muted"]))
        p.setFont(small)
        p.setPen(axis_pen)  # time axis
        p.drawLine(QPointF(self.LEFT, 176), QPointF(right, 176))
        for seconds in times:
            x = at_time(seconds)
            p.drawLine(QPointF(x, 176), QPointF(x, 180))
            if x <= right - 20:
                p.drawText(QRectF(x - 30 if seconds else x, 182, 60, 16),
                           (Qt.AlignHCenter if seconds else Qt.AlignLeft) | Qt.AlignTop, f"{seconds:g}")
        p.drawText(QRectF(0, 182, self.LEFT - 6, 16), Qt.AlignRight | Qt.AlignTop, "time (s)")
        if self.frames:
            p.setPen(QPen(QColor(THEME["ink"]), 1))
            p.drawLine(QPointF(at(self.index), 6), QPointF(at(self.index), 176))


def track_process(conn, rate, cancel, interval, buffer, ready, video, roi, method, out_root, center, flip):
    """Runs in its own process: in the window's process, painting made tracking 2.5 times slower."""
    due, shown, sent = time.monotonic(), 0.0, 0

    def report(n, total):
        nonlocal due
        now = time.monotonic()
        # frames arrive in bursts: catch up after a slow one, but never owe more than 0.2 s
        due = max(due + 1 / rate.value, now - 0.2)
        time.sleep(max(0, due - now))
        if n % 10 == 0 or n == total:
            conn.send(("progress", n, total))
        return not cancel.is_set()

    def show(frame, path, hits, statuses):
        nonlocal shown, sent
        # skip the update rather than wait while the window is still busy with the last one
        if ready.is_set() and time.monotonic() - shown >= interval and frame.size <= len(buffer):
            shown = time.monotonic()
            ready.clear()
            np.frombuffer(buffer, np.uint8, frame.size)[:] = frame.reshape(-1)  # a pipe is too slow for pictures
            conn.send(("live", frame.shape, path[sent:], hits[sent:], statuses[sent:]))  # only what is new
            sent = len(path)

    try:
        conn.send(("done", tp.process(video, roi, method, out_root, write_video=False, progress=report,
                                      on_frame=show, center=center, flip=flip)))
    except Exception as error:  # must report, not die silently
        conn.send(("failed", str(error)))
    finally:
        conn.close()


class Worker(QThread):
    """Starts the tracking process and turns its messages into signals."""

    progress = pyqtSignal(int, int)
    live = pyqtSignal(object, object)  # frame image, partial result
    INTERVAL = 1 / 30  # seconds between screen updates
    done = pyqtSignal(object)  # result dict, or None when cancelled
    failed = pyqtSignal(str)

    def __init__(self, video, roi, method, out_root, center, flip, rate, frame_bytes):
        super().__init__()
        self.args = (video, roi, method, out_root, center, flip)
        self.roi, self.center = roi, center
        self.rate = rate  # frames per second to aim for; the window changes it while we run
        self.frame_bytes = frame_bytes
        self.ready = None

    def shown(self):
        """The window has drawn the last picture and can take another."""
        self.ready.set()

    def run(self):
        try:
            self.follow()
        except EOFError:
            self.failed.emit("the tracking process stopped unexpectedly")
        except Exception as error:  # a worker thread must report, not die silently
            self.failed.emit(str(error))

    def follow(self):
        context = multiprocessing.get_context("spawn")  # forking a Qt program is not safe
        reader, writer = context.Pipe(duplex=False)
        rate, cancel = context.Value("d", self.rate), context.Event()
        buffer, self.ready = context.RawArray("B", self.frame_bytes), context.Event()
        self.ready.set()
        process = context.Process(target=track_process, daemon=True,
                                  args=(writer, rate, cancel, self.INTERVAL, buffer, self.ready, *self.args))
        process.start()
        writer.close()  # so that recv raises EOFError if the process dies
        path, hits, statuses = [], [], []
        try:
            while True:
                rate.value = self.rate
                if self.isInterruptionRequested():
                    cancel.set()
                if not reader.poll(0.05):
                    continue
                kind, *data = reader.recv()
                if kind == "progress":
                    self.progress.emit(*data)
                elif kind == "live":
                    shape, *new = data
                    for kept, more in zip((path, hits, statuses), new):
                        kept.extend(more)
                    frame = np.frombuffer(buffer, np.uint8, math.prod(shape)).reshape(shape)
                    # copies: the lists keep growing in this thread while the window reads them
                    self.live.emit(to_qimage(frame), {
                        "roi": self.roi, "frames": len(path), "path": path[:], "hits": hits[:],
                        "statuses": statuses[:], "disp": tp.displacement(path, self.center), "center": self.center})
                elif kind == "done":
                    self.done.emit(data[0])
                    return
                else:
                    self.failed.emit(data[0])
                    return
        finally:
            reader.close()  # a process still sending gets an error instead of waiting for us
            process.join(5)
            if process.is_alive():
                process.kill()


class Window(QWidget):
    def __init__(self, out_root=None, raw_dir=None):
        super().__init__()
        for name in ("Regular", "Bold"):
            QFontDatabase.addApplicationFont(str(ASSETS / f"JetBrainsMono-{name}.ttf"))
        self.setFont(QFont("JetBrains Mono"))  # the painted widgets use it too
        self.setWindowTitle("Pupil tracker")
        self.resize(1280, 820)
        self.out_root = out_root
        self.raw_dir = Path(raw_dir) if raw_dir else (Path(sys.executable).parent if getattr(sys, "frozen", False)
                                                  else Path(__file__).resolve().parent.parent) / "data" / "raw"  # frozen: next to the exe
        self.cap = self.video = self.worker = self.result = None
        self.index = self.frames = 0
        self.step, self.fps = 1, 30.0

        self.view, self.timeline = VideoView(), Timeline()
        self.open_button = QPushButton("Open file")
        self.method = Segmented((("Particle", "pf"), ("Kalman", "kalman")))
        self.flip = QPushButton("Flip")
        self.flip.setCheckable(True)
        self.flip.setChecked(True)
        self.reset_button = QPushButton("Reset ROI")
        self.trail_button = QPushButton("Trail")
        self.trail_button.setCheckable(True)
        self.trail_button.setChecked(True)
        self.trail_button.setToolTip("Show or hide the trajectory line")
        self.run_button = QPushButton("Track")
        self.run_button.setObjectName("record")
        self.bar = QProgressBar()
        self.bar.setTextVisible(False)
        self.status = QLabel()
        self.status.setWordWrap(True)
        self.play_button = QPushButton("Play")
        self.speed = Segmented([(f"{v}x", v) for v in (0.25, 0.5, 1, 2)], current=2)
        self.speed.setToolTip("Playback and tracking speed. Tracking cannot go faster than this computer computes.")
        self.export_button = QPushButton("Export CSV")
        self.folder_button = QPushButton("Open folder")

        self.clock = QLabel()
        self.clock.setObjectName("clock")
        self.clock.setAlignment(Qt.AlignRight)
        self.sub = QLabel()
        self.sub.setProperty("muted", True)
        self.sub.setAlignment(Qt.AlignRight)
        self.conn = QLabel()
        self.conn.setProperty("muted", True)
        self.videos = QListWidget()
        self.videos.setTextElideMode(Qt.ElideRight)
        self.theme_button = QPushButton()
        self.theme_button.setObjectName("theme")
        self.theme_button.setToolTip("Light or dark theme")
        self.view.setToolTip("Drag: search area (ROI). Click: eye centre (0, 0).")

        overlay = QHBoxLayout(self.view.buttons)
        overlay.setContentsMargins(0, 0, 0, 0)
        overlay.setSpacing(6)
        for button in (self.trail_button, self.flip, self.reset_button):
            button.setObjectName("vf")
            overlay.addWidget(button)

        def panel(*rows):
            box = QFrame()
            box.setObjectName("panel")
            column = QVBoxLayout(box)
            column.setContentsMargins(16, 14, 16, 14)
            column.setSpacing(8)
            for item in rows:
                if isinstance(item, str):
                    heading = QLabel(item)
                    heading.setObjectName("heading")
                    column.addWidget(heading)
                elif isinstance(item, QWidget):
                    column.addWidget(item, 1 if item is self.videos else 0)
                else:
                    column.addLayout(item)
            return box

        def line(*widgets):
            row = QHBoxLayout()
            row.setSpacing(8)
            for widget in widgets:
                if widget is None:
                    row.addStretch(1)
                else:
                    row.addWidget(widget)
            return row

        record = QHBoxLayout()
        record.addWidget(self.run_button, 0, Qt.AlignVCenter)
        record.addStretch(1)
        time_column = QVBoxLayout()
        time_column.setSpacing(0)
        time_column.addWidget(self.clock)
        time_column.addWidget(self.sub)
        record.addLayout(time_column)

        side = QWidget()
        side.setFixedWidth(SIDE)
        column = QVBoxLayout(side)
        column.setContentsMargins(0, 0, 0, 0)
        column.setSpacing(16)
        column.addWidget(panel(record))
        column.addWidget(panel("Tracking", self.method, self.bar, self.status))
        column.addWidget(panel("Videos", self.videos, line(self.open_button),
                               line(self.export_button, self.folder_button)), 1)

        title = QLabel("EYES pupil tracker")
        title.setObjectName("title")
        self.tabs = Segmented((("Tracker", 0), ("Camera", 1)))
        self.tabs.setFixedWidth(220)
        head = line(title, self.tabs if camera else None, None, self.conn, self.theme_button)
        self.tabs.setVisible(camera is not None)

        stage = QVBoxLayout()
        stage.setSpacing(16)
        stage.addWidget(self.view, 1)
        self.speed.setFixedWidth(220)
        self.play_button.setFixedWidth(90)
        stage.addWidget(panel(line(QLabel("Eye position (px)"), None, self.play_button, self.speed), self.timeline))
        body = QHBoxLayout()
        body.setSpacing(16)
        body.addLayout(stage, 1)
        body.addWidget(side)
        layout = QVBoxLayout(self)
        layout.setContentsMargins(16, 12, 16, 16)
        layout.setSpacing(12)
        layout.addLayout(head)
        self.pages = QStackedWidget()
        tracker_page = QWidget()
        tracker_page.setLayout(body)
        self.pages.addWidget(tracker_page)
        if camera:
            self.camera = camera.CameraPanel(self.raw_dir)
            self.pages.addWidget(self.camera)
            self.tabs.changed.connect(self.switch_page)
            self.camera.downloaded.connect(self.clip_downloaded)
        layout.addWidget(self.pages, 1)
        self.apply_theme(QSettings("eyes", "pupil-tracker").value("theme", "dark"))
        self.theme_button.clicked.connect(self.switch_theme)
        self.videos.itemClicked.connect(self.open_listed)
        self.list_videos()

        self.timer = QTimer(self)
        self.timer.setTimerType(Qt.PreciseTimer)  # the default timer makes playback stutter
        self.timer.timeout.connect(self.advance)
        self.open_button.clicked.connect(self.choose_video)
        self.reset_button.clicked.connect(self.reset_roi)
        self.run_button.clicked.connect(self.run_or_cancel)
        self.play_button.clicked.connect(self.toggle_play)
        self.export_button.clicked.connect(self.export_csv)
        self.folder_button.clicked.connect(self.open_folder)
        self.view.roi_drawn.connect(self.set_roi)
        self.view.center_picked.connect(self.set_center)
        self.timeline.seek.connect(self.show_frame)
        self.method.changed.connect(self.clear_result)
        self.flip.toggled.connect(self.flip_changed)
        self.trail_button.toggled.connect(self.show_trail)
        self.speed.changed.connect(self.set_speed)
        QShortcut(QKeySequence(Qt.Key_Space), self, self.toggle_play)
        QShortcut(QKeySequence(Qt.Key_Left), self, lambda: self.show_frame(self.index - 1))
        QShortcut(QKeySequence(Qt.Key_Right), self, lambda: self.show_frame(self.index + 1))
        self.videos.setFocusPolicy(Qt.NoFocus)  # keys must reach the shortcuts, not move the list
        self.refresh_controls()

    # -- camera tab ----------------------------------------------------------
    def switch_page(self):
        camera_page = self.tabs.currentData() == 1
        self.pages.setCurrentIndex(int(camera_page))
        self.camera.start() if camera_page else self.camera.stop()  # a closed tab must not hold one of the camera's 3 viewer slots

    def clip_downloaded(self, path):
        self.list_videos()
        if self.worker is None:  # do not pull the clip from under a running track
            self.tabs.setCurrentIndex(0)
            self.load(path)

    # -- theme ---------------------------------------------------------------
    def apply_theme(self, name):
        self.theme = name if name in THEMES else "dark"
        THEME.update(THEMES[self.theme])
        self.setStyleSheet(style_sheet(THEME))
        self.theme_button.setText("\u2600" if self.theme == "dark" else "\u263e")  # the theme it switches to
        self.fit_text()
        self.update()

    def switch_theme(self):
        self.apply_theme("light" if self.theme == "dark" else "dark")
        QSettings("eyes", "pupil-tracker").setValue("theme", self.theme)

    # -- video ---------------------------------------------------------------
    def list_videos(self):
        self.videos.clear()
        clips = sorted((f for f in self.raw_dir.glob("*") if f.suffix.lower() in (".mp4", ".avi", ".mov", ".mkv") and f.is_file()),  # not broken links
                       reverse=True) if self.raw_dir.is_dir() else []
        output = Path(self.out_root) if self.out_root else self.raw_dir.parent / "output"
        for clip in clips:
            tracked = "  tracked" if (output / clip.stem).is_dir() else ""
            item = QListWidgetItem(f"{clip_label(clip)}\n{clip.stat().st_size / 1e6:.1f} MB{tracked}")
            item.setData(Qt.UserRole, str(clip))
            item.setToolTip(clip.name)
            self.videos.addItem(item)
            if self.video and clip.resolve() == self.video.resolve():
                self.videos.setCurrentItem(item)

    def open_listed(self, item):
        # clicking the loaded clip again must not throw away its ROI, centre and result
        if not self.video or Path(item.data(Qt.UserRole)).resolve() != self.video.resolve():
            self.load(item.data(Qt.UserRole))

    def choose_video(self):
        name, _ = QFileDialog.getOpenFileName(self, "Open video", str(self.raw_dir),
                                              "Video (*.mp4 *.MP4 *.avi *.mov *.mkv);;All files (*)")
        if name:
            self.load(name)

    def load(self, name):
        cap = cv2.VideoCapture(str(name))
        ok, frame = tp.read_frame(cap, self.flip.isChecked())
        if not ok:
            self.say(f"Cannot read {Path(name).name}. Choose another video file.")
            self.list_videos()  # the highlight goes back to the loaded clip
            return
        self.timer.stop()
        self.cap, self.video = cap, Path(name)
        self.fps = cap.get(cv2.CAP_PROP_FPS) or 30
        self.frames = max(1, int(cap.get(cv2.CAP_PROP_FRAME_COUNT)))
        self.index = 0
        self.view.image = to_qimage(frame)
        self.timeline.fps, self.timeline.frames = self.fps, self.frames
        self.view.fps = self.fps
        self.conn.setText("\u25cf " + self.conn.fontMetrics().elidedText(self.video.name, Qt.ElideMiddle, 300))
        self.conn.setToolTip(self.video.name)
        self.list_videos()
        self.setWindowTitle(f"{self.video.name} - Pupil tracker")
        # drop everything that belongs to the previous video before choosing a new ROI
        self.view.roi = self.view.center = None
        self.view.index = self.timeline.index = 0
        self.say("")
        self.clear_result()
        self.reset_roi()  # may refuse a tiny frame and explain why
        self.show_time(0)

    def show_frame(self, index):
        if not self.cap or self.worker:
            return
        index = min(max(index, 0), self.frames - 1)
        if index != self.index:
            if 0 < index - self.index <= 8:  # reading on is fast, seeking is not
                for _ in range(index - self.index - 1):
                    self.cap.grab()
            else:
                self.cap.set(cv2.CAP_PROP_POS_FRAMES, index)
            ok, frame = tp.read_frame(self.cap, self.flip.isChecked())
            if not ok:  # some files report more frames than they hold
                self.timer.stop()
                self.cap.set(cv2.CAP_PROP_POS_FRAMES, self.index + 1)
                self.refresh_controls()
                return
            self.index = index
            self.view.image = to_qimage(frame)
        for widget in (self.view, self.timeline):
            widget.index = self.index
            widget.update()
        self.show_time(self.index)

    def show_time(self, index):
        self.clock.setText(clock_text(index / self.fps))
        self.sub.setText(f"of {clock_text(self.frames / self.fps)}" if self.cap else "no video")

    def toggle_play(self):
        if not self.cap or self.worker:  # while tracking the picture follows the tracker
            return
        if self.timer.isActive():
            self.timer.stop()
        else:
            if self.index >= self.frames - 1:
                self.show_frame(0)
            self.set_speed()
            self.timer.start()
        self.refresh_controls()

    def set_speed(self):
        """Above 1x skip frames: the screen cannot draw 60 full frames a second reliably."""
        value = self.speed.currentData()
        if self.worker:
            self.worker.rate = self.fps * value
        self.step = max(1, round(value))
        self.timer.setInterval(round(1000 * self.step / (self.fps * value)) if self.cap else 33)

    def advance(self):
        self.show_frame(self.index + self.step)
        if self.index >= self.frames - 1:
            self.timer.stop()
            self.refresh_controls()

    def show_trail(self, on):
        self.view.trail = on
        self.view.update()

    # -- ROI and tracking ----------------------------------------------------
    def flip_changed(self):
        if self.cap:  # ROI, centre and results belong to the other orientation
            self.rewind()
            self.reset_roi()

    def reset_roi(self):
        if self.view.image:
            self.set_roi(tp.default_roi(self.view.image.width(), self.view.image.height()))

    def set_roi(self, roi):
        try:
            tp.check_roi(roi, self.view.image.width(), self.view.image.height())
        except ValueError:
            self.say("That area is too small or too flat. Drag a wider and taller box around the eye.")
            return
        self.view.roi = roi
        self.view.center = tp.roi_center(roi)  # until the user clicks a better one
        self.say("")
        self.clear_result()

    def set_center(self, center):
        """Move (0, 0). Positions are already tracked, so results are only re-referenced."""
        if self.worker or not self.view.roi:
            return
        r = self.result
        if r:
            try:
                r["disp"] = tp.write_distances(r["csv"], r["series"], r["path"], center, r["fps"], r["statuses"])
            except OSError as error:
                self.say(f"Could not update the results: {error}")
                return
            r["center"] = center
        self.view.center = center
        self.say("")
        for widget in (self.view, self.timeline):
            widget.update()

    def clear_result(self):
        """Old results no longer match the ROI or filter on screen."""
        self.result = self.view.result = self.timeline.result = None
        self.bar.setValue(0)
        self.refresh_controls()
        for widget in (self.view, self.timeline):
            widget.update()

    def run_or_cancel(self):
        if self.worker:
            self.worker.requestInterruption()
            self.say("Cancelling")
            return
        self.timer.stop()
        self.clear_result()
        self.worker = Worker(self.video, self.view.roi, self.method.currentData(), self.out_root, self.view.center,
                             self.flip.isChecked(), self.fps * self.speed.currentData(),
                             self.view.image.width() * self.view.image.height() * 3)
        self.worker.progress.connect(self.on_progress)
        self.worker.live.connect(self.on_live)
        self.worker.done.connect(self.on_done)
        self.worker.failed.connect(self.on_failed)
        self.say("")
        self.refresh_controls()
        self.view.rate, self.samples = 0.0, []
        self.worker.start()

    def on_live(self, image, partial):
        """Show the frame being tracked."""
        # rate over the last second of updates
        now = time.monotonic()
        self.samples.append((now, partial["frames"]))
        while len(self.samples) > 2 and now - self.samples[0][0] > 1:
            self.samples.pop(0)
        start, first = self.samples[0]
        if now - start > 0.2:
            self.view.rate = (partial["frames"] - first) / (now - start)
        self.view.image = image
        for widget in (self.view, self.timeline):
            widget.result, widget.index = partial, partial["frames"] - 1
        self.timeline.frames = max(self.frames, partial["frames"])
        for widget in (self.view, self.timeline):
            widget.update()
        self.show_time(partial["frames"] - 1)
        if self.worker:
            self.view.repaint()  # draw now, so that the next picture is only asked for afterwards
            self.worker.shown()

    def rewind(self):
        """Put the first frame back after live display moved the picture."""
        self.cap.set(cv2.CAP_PROP_POS_FRAMES, 0)
        self.index = -1
        self.show_frame(0)

    def on_progress(self, n, total):
        self.bar.setRange(0, max(total, n))
        self.bar.setValue(n)

    def finish_worker(self):
        self.worker.wait()
        self.worker = None

    def on_failed(self, message):
        self.finish_worker()
        self.say(f"Tracking stopped: {message}")
        self.clear_result()
        self.rewind()

    def on_done(self, result):
        self.finish_worker()
        if result is None:
            self.say("Cancelled")
            self.clear_result()
            self.rewind()
            return
        self.result = result
        self.frames = self.timeline.frames = result["frames"]
        self.view.result = self.timeline.result = result
        self.bar.setRange(0, 1)
        self.bar.setValue(1)
        self.say(f"Found {result['found']}/{result['frames']}, outliers {result['outliers']}")
        self.list_videos()  # this clip now counts as tracked
        self.refresh_controls()
        self.rewind()

    # -- results -------------------------------------------------------------
    def export_csv(self):
        source = self.result["csv"]
        name, _ = QFileDialog.getSaveFileName(self, "Export CSV", f"{self.video.stem}_{source.name}", "CSV (*.csv)")
        if not name:
            return
        try:
            shutil.copyfile(source, name)
            self.say(f"Exported to {name}")
        except OSError as error:  # includes saving onto the source file itself
            self.say(f"Could not export: {error}")

    def open_folder(self):
        QDesktopServices.openUrl(QUrl.fromLocalFile(str(self.result["csv"].parent.resolve())))

    def say(self, text):
        self.status.setText(text)
        self.fit_text()

    def fit_text(self):
        """Qt layouts do not pass wrapped-text height up through the panels, so reserve it here."""
        self.status.ensurePolished()
        width = SIDE - 32  # side column minus the panel margins
        self.status.setMinimumHeight(self.status.heightForWidth(width) if self.status.text() else 0)

    def refresh_controls(self):
        busy, loaded, done = self.worker is not None, self.cap is not None, self.result is not None
        self.run_button.setText("\u25a0  Stop" if busy else "\u25cf  Track")
        self.run_button.setProperty("busy", busy)
        self.run_button.style().unpolish(self.run_button)  # Qt re-reads property selectors only on repolish
        self.run_button.style().polish(self.run_button)
        self.run_button.setEnabled(loaded and self.view.roi is not None)
        for widget in (self.open_button, self.method, self.flip):
            widget.setEnabled(not busy)
        self.reset_button.setEnabled(loaded and not busy)
        self.view.busy = busy
        self.videos.setEnabled(not busy)
        self.view.place_buttons()
        self.view.update()
        if not loaded:
            self.conn.setText("\u25cb No video")
            self.show_time(0)
        self.play_button.setEnabled(loaded and not busy)
        self.timeline.setEnabled(not busy)
        self.play_button.setText("Pause" if self.timer.isActive() else "Play")
        self.export_button.setEnabled(done)
        self.folder_button.setEnabled(done)

    def closeEvent(self, event):
        if self.worker:  # destroying a running QThread aborts the process
            self.worker.requestInterruption()
            self.worker.wait()
        event.accept()


def selftest(shot=None, video=None, theme=None):
    from PyQt5.QtCore import QEventLoop

    app = QApplication.instance() or QApplication(sys.argv[:1])
    with tempfile.TemporaryDirectory() as tmp:
        synthetic = video is None
        if synthetic:
            video = Path(tmp) / "disk.avi"
            writer = cv2.VideoWriter(str(video), cv2.VideoWriter_fourcc(*"MJPG"), 30, (640, 480))
            for i in range(30):
                frame = np.full((480, 640, 3), 150, np.uint8)
                cv2.circle(frame, (300 + 2 * i, 240), 25, (30, 30, 30), -1)
                writer.write(frame)
            writer.release()
        window = Window(out_root=Path(tmp) / "out", raw_dir=Path(video).parent)
        listed = [window.videos.item(i).data(Qt.UserRole) for i in range(window.videos.count())]
        assert str(video) in listed, listed
        window.videos.itemClicked.emit(window.videos.item(listed.index(str(video))))
        assert window.video == Path(video) and window.cap is not None
        assert window.sub.text().startswith("of "), window.sub.text()
        assert clip_label(Path("00003_20261206-153041.MP4")) == "06 Dec 15:30" and clock_text(3725) == "01:02:05"
        window.show()
        window.set_center((100, 100))
        window.open_listed(window.videos.item(listed.index(str(video))))
        assert window.view.center == (100, 100)
        window.video = Path(os.path.relpath(video))  # as when opened from the command line
        window.open_listed(window.videos.item(listed.index(str(video))))
        assert window.view.center == (100, 100)
        window.video = Path(video)
        assert "JetBrains Mono" in QFontDatabase().families()
        for name in ("light", "dark"):
            window.apply_theme(name)
            assert THEME["base"] == THEMES[name]["base"]
        if theme:
            window.apply_theme(theme)
        window.load(video)
        app.processEvents()
        window.say("Tracking stopped: " + "a very long reason " * 8)
        window.resize(window.minimumSizeHint())  # the worst case
        app.processEvents()
        assert window.status.height() >= window.status.heightForWidth(window.status.width()), window.status.height()
        assert window.status.geometry().top() >= window.bar.geometry().bottom()
        for widget in (window.open_button, window.reset_button, window.run_button, window.export_button):
            assert widget.height() >= widget.sizeHint().height(), widget.text()
        window.resize(1280, 820)
        window.say("")
        window.set_roi((0, 0, 5, 5))  # refused, the default stays
        assert window.view.roi == tp.default_roi(window.view.image.width(), window.view.image.height())

        def track(cancel=False):
            loop = QEventLoop()
            window.run_or_cancel()
            window.worker.done.connect(loop.quit)
            window.worker.failed.connect(loop.quit)
            if cancel:
                window.run_or_cancel()
            loop.exec_()
            app.processEvents()

        seen = []
        window.timeline.seek.connect(seen.append)
        track(cancel=True)
        assert window.index == 0
        assert window.result is None and not list((Path(tmp) / "out").rglob("*.csv"))
        Worker.INTERVAL = 0  # the synthetic clip finishes within one interval
        live, usable = [], []
        original = window.on_live
        window.on_live = lambda image, partial: (live.append(partial["frames"]),
                                                 usable.append((window.trail_button.isEnabled(), window.flip.isEnabled())),
                                                 original(image, partial))
        track()
        assert len(live) > 1 and live == sorted(live), live  # the graph grew while tracking
        assert set(usable) == {(True, False)}, usable  # the trail can be switched while tracking
        assert window.index == 0
        assert window.result and window.result["csv"].exists(), window.status.text()
        assert window.result["found"] > window.result["frames"] * 0.9
        before = window.result["disp"].copy()
        cx, cy = window.result["center"]
        window.set_center((cx + 10, cy + 5))  # graph and CSV follow without tracking again
        moved = window.result["disp"] - before
        assert np.allclose(moved[np.isfinite(moved[:, 0])], (10, 5))  # NaN rows are lost frames
        first = window.result["csv"].read_text().splitlines()[1].split(",")
        assert len(first) == 10 and abs(float(first[8]) - window.result["disp"][0, 0]) < 0.06, first
        window.result["series"].unlink()
        window.result["series"].mkdir()  # make the update fail
        kept, text = window.result["center"], window.result["csv"].read_text()
        window.set_center((cx, cy))
        assert window.view.center == window.result["center"] == kept and window.result["csv"].read_text() == text
        window.result["series"].rmdir()
        for choice, step, interval in ((0, 1, 133), (1, 1, 67), (2, 1, 33), (3, 2, 33)):
            window.speed.setCurrentIndex(choice)
            assert window.step == step and abs(window.timer.interval() - interval) <= 1, window.timer.interval()
        window.show_frame(0)
        window.advance()  # 2x skips a frame and must still show the right picture
        shown = window.view.image.copy()
        cap = cv2.VideoCapture(str(video))
        cap.set(cv2.CAP_PROP_POS_FRAMES, 2)
        assert window.index == 2 and shown == to_qimage(tp.read_frame(cap, True)[1])
        paced = ((1, 1.9), (3, 0.45)) if synthetic else ()  # a real clip would take minutes
        for choice, seconds in paced:  # 30 frames at 15 and at 60 per second
            window.speed.setCurrentIndex(choice)
            began = time.monotonic()
            track()
            assert window.result and time.monotonic() - began >= seconds * (window.result["frames"] / 30), choice
        window.speed.setCurrentIndex(2)
        assert nice_step(35, 8) == 5 and nice_step(110, 3) == 50
        window.show_frame(window.frames // 2)
        with_trail = window.view.grab().toImage()
        window.trail_button.setChecked(False)
        assert window.view.grab().toImage() != with_trail and window.result
        window.trail_button.setChecked(True)
        assert window.view.grab().toImage() == with_trail
        window.show_frame(window.frames - 1)
        assert window.index == window.frames - 1
        app.processEvents()
        if shot:
            window.grab().save(str(shot))
        window.show_frame(0)
        upright = window.view.image.copy()
        window.flip.setChecked(False)  # shows the other orientation and drops the results
        assert window.result is None and window.view.image == upright.mirrored(False, True)
        window.flip.setChecked(True)
        assert window.view.image == upright
        tiny = Path(tmp) / "tiny.avi"
        writer = cv2.VideoWriter(str(tiny), cv2.VideoWriter_fourcc(*"MJPG"), 30, (100, 100))
        writer.write(np.zeros((100, 100, 3), np.uint8))
        writer.release()
        window.load(tiny)  # nothing from the previous video may remain
        assert window.view.index == window.timeline.index == 0
        assert window.result is None and window.view.roi is None and window.status.text()
        assert not window.run_button.isEnabled() and not window.export_button.isEnabled()
        window.close()
    print("selftest ok")


def main():
    if "--selftest" in sys.argv:
        os.environ["QT_QPA_PLATFORM"] = "offscreen"
        return selftest()
    app = QApplication(sys.argv)
    window = Window()
    window.show()
    if len(sys.argv) > 1:
        window.load(sys.argv[1])
    sys.exit(app.exec_())


if __name__ == "__main__":
    multiprocessing.freeze_support()  # the frozen exe starts its tracking process by re-running itself
    main()
