"""Desktop USB client for the XIAO cam: live view + camera controls,
talking to the firmware over USB CDC serial instead of WiFi. Single file
by design — see docs/superpowers/specs/2026-09-17-usb-gui-prototype-design.md.
"""

import os
import queue
import re
import threading
import time

import serial
import serial.tools.list_ports

SYNC = bytes([0xAA, 0x55])
FILE_SYNC = bytes([0xDD, 0x44])
JPEG_SOI = b"\xff\xd8"
JPEG_EOI = b"\xff\xd9"

# A reply at the END of a line, so one glued onto leading noise (leftover
# bytes of a damaged frame with no 0x0A of their own) is still recovered.
# Printable ASCII only: decoded binary noise turns into U+FFFD and can't
# be part of a match.
REPLY_RE = re.compile(r"(?:OK(?::[ -~]*)?|ERR:[ -~]*)$")


MAX_FRAME_LEN = 5_000_000
MAX_FILE_CHUNK_LEN = 65_536


def extract_frame(buf):
    while True:
        i = buf.find(SYNC)
        if i == -1:
            # No sync yet; keep the buffer unchanged for text or next frame data
            return None, buf
        if i > 0:
            del buf[:i]
        if len(buf) < 6:
            return None, buf
        length = int.from_bytes(buf[2:6], "little")
        if length <= 0 or length > MAX_FRAME_LEN:
            # Bogus length: this sync marker is a false positive (e.g.
            # found inside JPEG payload bytes during a mid-stream connect,
            # or a resync after a desync at connect time). Drop just the 2
            # sync bytes and re-scan for a real one, instead of waiting
            # forever for a buffer that will never reach this "length".
            del buf[:2]
            continue
        total = 6 + length
        if buf[6:8] == JPEG_SOI:
            # USB CDC drops bytes when its TX buffer stays full past the
            # core's write timeout, so a frame can arrive shorter than its
            # header says. Trusting the length would then swallow whatever
            # follows (e.g. a command's "OK\n" reply) -- and wait forever if
            # nothing follows, which is exactly the case after RECORD, since
            # recording priority stops live frames. A JPEG ends at its EOI
            # (0xFFD9 can't occur inside entropy-coded data thanks to 0xFF
            # byte-stuffing), so end the frame there.
            eoi = buf.find(JPEG_EOI, 8, total)
            if eoi != -1:
                total = eoi + 2
        if len(buf) < total:
            return None, buf
        frame = bytes(buf[6:total])
        del buf[:total]
        return frame, buf


def extract_file_chunk(buf):
    """Same framing as extract_frame (sync + u32-LE length + bytes), but
    with FILE_SYNC and a length of 0 is a valid, meaningful chunk (the
    end-of-file marker) rather than a rejected one. Returns (chunk, buf):
    chunk is None while waiting for more data, b"" for the EOF marker, or
    the chunk's bytes otherwise.
    """
    while True:
        i = buf.find(FILE_SYNC)
        if i == -1:
            return None, buf
        if i > 0:
            del buf[:i]
        if len(buf) < 6:
            return None, buf
        length = int.from_bytes(buf[2:6], "little")
        if length > MAX_FILE_CHUNK_LEN:
            del buf[:2]
            continue
        total = 6 + length
        if len(buf) < total:
            return None, buf
        chunk = bytes(buf[6:total])
        del buf[:total]
        return chunk, buf


def extract_line(buf):
    nl = buf.find(b"\n")
    if nl == -1:
        return None, buf
    raw = bytes(buf[:nl])
    del buf[:nl + 1]
    return raw.rstrip(b"\r").decode("ascii", errors="replace"), buf


def demux_step(buf):
    """Pull the next complete item (a reply line, a frame, or a file chunk)
    out of buf, in actual stream order.

    An item is only recognized as such if its marker (a '\\n' for a line,
    the 2-byte sync for a frame or a file chunk) comes before either of the
    other two candidates — a naive "drain all of one kind, then the next"
    approach discards whatever sits in front of the next marker, because
    each extractor deletes everything before the marker it finds. Picking
    whichever candidate's marker has the lowest byte offset is also what
    stops a stray 0x0A / sync-like byte pair inside frame or file payload
    data from being mistaken for a different kind of marker.

    Returns (kind, value, buf) where kind is "line", "frame", "file_chunk",
    or None if nothing complete is available yet (value is None then).

    A byte pair matching SYNC/FILE_SYNC, or a 0x0A, can also turn up by pure
    chance inside leading noise that precedes the next real marker (e.g. a
    torn read boundary splitting a 2-byte marker, or a stray byte from
    outside this module's own writes on the wire — see g_serialLock's scope
    comment in usbstream.cpp). If that noise happens to contain a 0x0A
    before the real marker, "line" would otherwise win and extract_line()
    would hand back binary garbage decoded as text, which a caller could
    mistake for a genuine reply. Guard against that by only trusting a
    "line" whose content actually looks like this protocol's replies.
    """
    while True:
        nl = buf.find(b"\n")
        fi = buf.find(SYNC)
        ci = buf.find(FILE_SYNC)
        candidates = [(pos, kind) for pos, kind in ((nl, "line"), (fi, "frame"), (ci, "file_chunk")) if pos != -1]
        if not candidates:
            return None, None, buf
        _, winner = min(candidates)

        if winner == "line":
            line, buf = extract_line(buf)
            if line is None:
                return None, None, buf
            m = REPLY_RE.search(line)
            if m:
                return "line", m.group(0), buf
            continue  # not a real reply -- noise, discard and keep scanning
        if winner == "file_chunk":
            chunk, buf = extract_file_chunk(buf)
            return (None, None, buf) if chunk is None else ("file_chunk", chunk, buf)
        frame, buf = extract_frame(buf)
        return (None, None, buf) if frame is None else ("frame", frame, buf)


class UsbTransport:
    def __init__(self, on_frame, on_status=None, on_disconnect=None):
        self._on_frame = on_frame
        self._on_status = on_status
        self._on_disconnect = on_disconnect
        self._port = None
        self._buf = bytearray()
        self._reply_q = queue.Queue()
        self._reader_thread = None
        self._stop = threading.Event()
        self._download_buf = None       # bytearray while a download is in progress, else None
        self._download_done = threading.Event()

    def list_ports(self):
        return [p.device for p in serial.tools.list_ports.comports()]

    def connect(self, port_name, baudrate=921600):
        self.disconnect()
        self._port = serial.Serial(port_name, baudrate=baudrate, timeout=0.05)
        self._stop.clear()
        self._reader_thread = threading.Thread(target=self._read_loop, daemon=True)
        self._reader_thread.start()

    def disconnect(self):
        self._stop.set()
        if self._reader_thread:
            self._reader_thread.join(timeout=1.0)
            self._reader_thread = None
        if self._port:
            self._port.close()
            self._port = None
        self._buf.clear()

    def is_connected(self):
        port = self._port
        return port is not None and port.is_open

    def send_command(self, line, timeout=5.0):
        # Must stay comfortably above usbstream.cpp's writeReply() lock-wait
        # budget (2000ms as of this writing) -- a client timeout equal to or
        # close to that ties the race under live-frame contention: the
        # firmware's reply can arrive just after the client already gave up,
        # surfacing a working command (e.g. RECORD) as a client-side failure.
        port = self._port
        if port is None or not port.is_open:
            raise RuntimeError("not connected")
        with self._reply_q.mutex:
            self._reply_q.queue.clear()
        port.write((line + "\n").encode("ascii"))
        try:
            return self._reply_q.get(timeout=timeout)
        except queue.Empty:
            raise TimeoutError(f"no reply to {line!r}")

    def _read_loop(self):
        while not self._stop.is_set():
            try:
                chunk = self._port.read(4096)
            except (OSError, serial.SerialException):
                # Cable pulled / device reset: stop treating the port as
                # connected so is_connected() and send_command() reflect
                # reality immediately, without waiting on disconnect()'s
                # thread-join (we ARE that thread).
                try:
                    self._port.close()
                except Exception:
                    pass
                self._port = None
                if self._on_disconnect:
                    self._on_disconnect()
                break
            if chunk:
                self._buf.extend(chunk)
            while True:
                kind, value, self._buf = demux_step(self._buf)
                if kind is None:
                    break
                if kind == "line":
                    self._reply_q.put(value)
                    if self._on_status and value.startswith("OK:"):
                        self._on_status(value)
                elif kind == "file_chunk":
                    if self._download_buf is None:
                        continue  # stray/unexpected chunk with no download in progress
                    if value == b"":  # EOF marker
                        self._download_done.set()
                    else:
                        self._download_buf.extend(value)
                else:
                    self._on_frame(value)

    def download(self, save_path, timeout=30.0):
        """Requests the firmware's last finished recording and writes it to
        save_path. Raises the same errors send_command() would (not
        connected, ERR:<reason> reply, timeout) if the firmware refuses;
        raises TimeoutError if the file transfer itself stalls.
        """
        self._download_buf = bytearray()
        self._download_done.clear()
        try:
            reply = self.send_command("DOWNLOAD", timeout=timeout)
            if reply != "OK":
                raise RuntimeError(reply)
            if not self._download_done.wait(timeout=timeout):
                raise TimeoutError("download stalled: no EOF marker received")
            with open(save_path, "wb") as f:
                f.write(self._download_buf)
            return save_path
        finally:
            self._download_buf = None


HTML = """
<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<title>XIAO Cam — USB</title>
<style>
  body { font-family: system-ui, sans-serif; background: #111; color: #eee; text-align: center; padding: 1.5rem; }
  button { font-size: 1rem; padding: 0.5rem 1.5rem; cursor: pointer; margin: 0.25rem; }
  button:disabled { cursor: default; opacity: 0.5; }
  #frame { max-width: 85vw; margin-top: 1rem; border: 1px solid #333; }
  #stats, #message { margin-top: 0.5rem; color: #888; font-size: 0.9rem; }
  .controls { margin-top: 1rem; }
  label { display: inline-block; margin: 0 0.75rem; }
</style>
</head>
<body>
  <h1>XIAO Cam — USB</h1>
  <select id="port"></select>
  <button id="connect">Connect</button>
  <div><img id="frame" alt="(not connected)"></div>
  <div id="stats">0 fps</div>
  <div class="controls">
    <button id="record">Record</button>
    <button id="download">Download last recording</button>
    <label>Resolution
      <select id="resolution">
        <option value="vga">VGA</option>
        <option value="svga" selected>SVGA</option>
        <option value="uxga">UXGA</option>
      </select>
    </label>
    <label>Brightness
      <input id="brightness" type="range" min="-2" max="2" step="1" value="0">
    </label>
    <label><input id="grayscale" type="checkbox"> Grayscale</label>
  </div>
  <div id="message">Ready</div>

<script>
const portSel = document.getElementById('port');
const connectBtn = document.getElementById('connect');
const img = document.getElementById('frame');
const stats = document.getElementById('stats');
const message = document.getElementById('message');
let frameCount = 0, lastFpsTime = performance.now(), currentUrl = null;

async function refreshPorts() {
  const ports = await pywebview.api.list_ports();
  portSel.innerHTML = ports.map(p => `<option value="${p}">${p}</option>`).join('');
}

connectBtn.addEventListener('click', async () => {
  try {
    if (!portSel.value) { message.textContent = 'No serial port selected — plug in the board and try again'; return; }
    await pywebview.api.connect(portSel.value);
    connectBtn.disabled = true;
    connectBtn.textContent = 'Connected';
    message.textContent = 'Connected';
  } catch (err) {
    message.textContent = `connect failed: ${err}`;
  }
});

const recordBtn = document.getElementById('record');
let recording = false;
recordBtn.addEventListener('click', async () => {
  try {
    message.textContent = await pywebview.api.record();
    recording = !recording;
    recordBtn.textContent = recording ? 'Stop' : 'Record';
  } catch (err) {
    message.textContent = String(err);
  }
});

document.getElementById('download').addEventListener('click', async (e) => {
  const btn = e.target;
  btn.disabled = true;
  message.textContent = 'Downloading (live view will freeze until it finishes, can take a while for larger files)...';
  try { message.textContent = await pywebview.api.download(); }
  catch (err) { message.textContent = `download failed: ${err}`; }
  finally { btn.disabled = false; }
});

document.getElementById('resolution').addEventListener('change', async (e) => {
  try { message.textContent = await pywebview.api.set_resolution(e.target.value); }
  catch (err) { message.textContent = String(err); }
});

document.getElementById('brightness').addEventListener('change', async (e) => {
  try { message.textContent = await pywebview.api.set_brightness(e.target.value); }
  catch (err) { message.textContent = String(err); }
});

document.getElementById('grayscale').addEventListener('change', async (e) => {
  try { message.textContent = await pywebview.api.set_grayscale(e.target.checked ? 'gray' : 'color'); }
  catch (err) { message.textContent = String(err); }
});

// Called from Python (reader thread) via evaluate_js for every decoded frame.
function pushFrame(base64Jpeg) {
  if (currentUrl) URL.revokeObjectURL(currentUrl);
  img.src = 'data:image/jpeg;base64,' + base64Jpeg;
  frameCount++;
  const now = performance.now();
  if (now - lastFpsTime >= 1000) {
    stats.textContent = `${frameCount} fps`;
    frameCount = 0;
    lastFpsTime = now;
  }
}

// Called from Python via evaluate_js when the reader thread detects a
// closed/errored port (cable pull, device reset). Flips the UI back to a
// disconnected state so the user can reconnect without restarting the app.
function setDisconnected() {
  connectBtn.disabled = false;
  connectBtn.textContent = 'Connect';
  message.textContent = 'Disconnected';
  recording = false;
  recordBtn.textContent = 'Record';
}

// pywebview injects window.pywebview.api asynchronously after the page
// loads; calling refreshPorts() before that fires leaves the dropdown
// empty with no retry. Wait for the ready event instead.
window.addEventListener('pywebviewready', refreshPorts);
</script>
</body>
</html>
"""


class Api:
    def __init__(self):
        self._window = None
        # evaluate_js() crosses into the webview's own event loop and can
        # block for a non-trivial time (tens to hundreds of ms). Calling it
        # directly from UsbTransport's reader thread (as this used to do)
        # risks stalling that thread long enough for the OS-level USB CDC
        # buffer to fill and silently drop incoming bytes -- observed in
        # practice as a DOWNLOAD losing a few KB from the middle of a file
        # right after live view had been running. A dedicated pusher thread
        # with a single-slot "latest frame wins" handoff keeps the reader
        # thread's loop free of any UI-side latency.
        self._latest_frame = None
        self._frame_lock = threading.Lock()
        self._frame_available = threading.Event()
        self._pusher_thread = threading.Thread(target=self._pusher_loop, daemon=True)
        self._pusher_thread.start()
        self._transport = UsbTransport(
            on_frame=self._queue_frame, on_disconnect=self._handle_disconnect
        )

    def set_window(self, window):
        self._window = window

    def _queue_frame(self, jpeg_bytes):
        with self._frame_lock:
            self._latest_frame = jpeg_bytes
        self._frame_available.set()

    def _pusher_loop(self):
        import base64
        while True:
            self._frame_available.wait()
            self._frame_available.clear()
            with self._frame_lock:
                frame, self._latest_frame = self._latest_frame, None
            if frame is None or self._window is None:
                continue
            b64 = base64.b64encode(frame).decode("ascii")
            try:
                self._window.evaluate_js(f"pushFrame('{b64}')")
            except Exception:
                pass

    def _handle_disconnect(self):
        if self._window:
            self._window.evaluate_js("setDisconnected()")

    def list_ports(self):
        return self._transport.list_ports()

    def connect(self, port_name):
        self._transport.connect(port_name)
        return "connected"

    def record(self):
        return self._transport.send_command("RECORD")

    def set_resolution(self, value):
        return self._transport.send_command(f"RES:{value}")

    def set_brightness(self, value):
        return self._transport.send_command(f"BRIGHT:{value}")

    def set_grayscale(self, value):
        return self._transport.send_command(f"COLOR:{value}")

    def download(self):
        downloads_dir = os.path.join(os.path.dirname(os.path.abspath(__file__)), "downloads")
        os.makedirs(downloads_dir, exist_ok=True)
        filename = time.strftime("recording_%Y%m%d_%H%M%S.avi")
        save_path = os.path.join(downloads_dir, filename)
        # Effective throughput is USB-CDC-bandwidth-bound, roughly ~200KB/s in
        # testing -- a few-MB recording can legitimately take most of a
        # minute. Generous on purpose: retrying a still-in-flight download
        # (because an earlier attempt's timeout was too impatient) makes the
        # new attempt capture the old one's late-arriving tail bytes instead
        # of its own, corrupting the file. Let one attempt actually finish.
        self._transport.download(save_path, timeout=120.0)
        return f"saved to {save_path}"


if __name__ == "__main__":
    import webview

    api = Api()
    window = webview.create_window("XIAO Cam — USB", html=HTML, js_api=api, width=900, height=700)
    api.set_window(window)
    webview.start()
