#!/usr/bin/env python3
"""Track the dark iris/pupil inside a centre ROI. Outputs an annotated video and a CSV.

A Kalman filter (default) or a particle filter (--filter pf, Monte Carlo localisation as in AMCL)
smooths the path and rejects outliers. The path is drawn on the video and saved as a PNG.
Video: green = accepted detection, orange = rejected outlier, red cross = filtered position.

    python3 script/track_pupil.py data/raw/video.MP4               # default centre ROI, Kalman
    python3 script/track_pupil.py data/raw/video.MP4 --filter pf   # particle filter
    python3 script/track_pupil.py data/raw/video.MP4 --select      # draw the ROI with the mouse
    python3 script/track_pupil.py --selftest
"""
import argparse
import csv
from collections import deque
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import cv2
import numpy as np

ROI = (0.35, 0.35, 0.30, 0.32)  # x, y, w, h as fractions of the frame
RADII = (0.11, 0.15)  # iris radius as a fraction of ROI width; change if you change the ROI size
SCALE = 0.5           # search resolution
DARK_WEIGHT = 1.0     # penalty for a disk that is not among the darkest parts of the ROI
MIN_SCORE = 0.0       # grey levels; below this the frame is reported as not found
GATE = 60             # px; a detection farther than this from the prediction is an outlier
CONFIRM = 3           # rejected detections in a row that agree with each other: a real saccade
MAX_REJECT = 5        # frames without an accepted detection before the old track is dropped
MIN_ROI = 40          # px; smaller ROIs cannot hold the search kernels
PARTICLES = 800
TEMPERATURE = 3.0     # score units; smaller trusts the best-looking particles more
INJECT = 0.05         # share of particles re-seeded at the detection, and again anywhere (recovery)
TRAIL = 30            # frames of trajectory drawn on the video


POOL = ThreadPoolExecutor()  # OpenCV releases the GIL, so the radii are searched in parallel


AHEAD = 4  # frames searched at the same time; more did not run faster on 16 cores
# not POOL: a frame job waiting inside POOL for its own radius jobs could deadlock it
FRAMES = ThreadPoolExecutor(AHEAD)


def disk_kernels(r):
    """Mean filters for: the iris disk, and the outer ring left, right and below it."""
    n = int(r * 1.4) + 1
    yy, xx = np.mgrid[-n:n + 1, -n:n + 1]
    d = np.hypot(xx, yy)
    ring = (d > 1.05 * r) & (d <= 1.4 * r)
    # no "above" sector: the upper eyelid covers it
    parts = (d <= 0.95 * r, ring & (-xx > np.abs(yy)), ring & (xx > np.abs(yy)), ring & (yy >= np.abs(xx)))
    return [(m / m.sum()).astype(np.float32) for m in parts]


def score_map(roi_bgr):
    """Return (score, radius) maps at SCALE resolution; score is -inf where no disk fits.

    Iris localisation after Daugman: the circle with the largest dark-inside / bright-outside step.
    """
    gray = roi_bgr[:, :, 2]  # red channel: skin and sclera stay bright, the iris stays dark
    gray = cv2.resize(gray, None, fx=SCALE, fy=SCALE, interpolation=cv2.INTER_AREA)
    # fill small glare spots so they do not count against the dark disk
    gray = cv2.morphologyEx(gray, cv2.MORPH_OPEN, cv2.getStructuringElement(cv2.MORPH_ELLIPSE, (9, 9)))
    gray = gray.astype(np.float32)
    darkest = np.percentile(gray, 2)
    best = np.full(gray.shape, -np.inf, np.float32)
    radius = np.zeros(gray.shape, np.float32)
    lo, hi = (f * gray.shape[1] for f in RADII)

    def one_radius(r):
        inside, left, right, below = (cv2.filter2D(gray, -1, k) for k in disk_kernels(r))
        sides = np.maximum(left, right) + np.minimum(left, right) + below
        return r, sides / 3 - inside - DARK_WEIGHT * (inside - darkest)

    for r, score in POOL.map(one_radius, np.arange(lo, hi + 1, 2)):  # map keeps the order
        m = int(r)  # the whole disk must be inside the ROI
        valid = score[m:-m, m:-m]
        if not valid.size:
            continue
        better = valid > best[m:-m, m:-m]
        best[m:-m, m:-m][better] = valid[better]
        radius[m:-m, m:-m][better] = r
    return best, radius


def detect(roi_bgr, maps=None):
    """Return (cx, cy, radius) in ROI pixels, or None (blink / not found)."""
    score, radius = maps or score_map(roi_bgr)
    _, peak, _, (px, py) = cv2.minMaxLoc(score)
    if not peak > MIN_SCORE:
        return None
    return px / SCALE, py / SCALE, float(radius[py, px]) / SCALE


def scored_frames(cap, frame, roi, flip):
    """Yield (frame, score_map of its ROI) in order, starting with `frame`, working AHEAD frames in advance."""
    x, y, rw, rh = roi
    waiting = deque()
    ok = True
    while True:
        while ok and len(waiting) < AHEAD:
            waiting.append((frame, FRAMES.submit(score_map, frame[y:y + rh, x:x + rw])))
            ok, frame = read_frame(cap, flip)
        if not waiting:
            return
        done, job = waiting.popleft()
        yield done, job.result()


class ParticleTracker:
    """Monte Carlo localisation of the iris: particles (x, y, vx, vy) in ROI pixels."""

    def __init__(self, seed=0):
        self.rng = np.random.default_rng(seed)  # fixed seed: reruns give the same CSV
        self.p = None
        self.bad = 0

    def update(self, z, score):
        """z is the detection (x, y) or None, score the score_map. Same return as Tracker.update."""
        rng, n = self.rng, PARTICLES
        h, w = score.shape
        limit = np.array([w - 1, h - 1]) / SCALE
        if z is None:  # blink: the image says nothing, so do not move the particles
            self.bad += 1
            if self.p is None or self.bad > MAX_REJECT:
                self.p = None
                return None, "miss"
            return self.pos, "miss"
        self.bad = 0
        if self.p is None:
            self.p = np.zeros((n, 4))
            self.p[:, :2] = z + rng.normal(0, 8, (n, 2))
        p = self.p
        # motion model: damped velocity plus noise wide enough for small saccades
        p[:, 2:] = 0.5 * p[:, 2:] + rng.normal(0, 6, (n, 2))
        p[:, :2] += p[:, 2:] + rng.normal(0, 8, (n, 2))
        k = int(n * INJECT)
        p[:k, :2] = z + rng.normal(0, 5, (k, 2))
        p[k:2 * k, :2] = rng.uniform(0, 1, (k, 2)) * limit
        p[:2 * k, 2:] = 0
        p[:, :2] = np.clip(p[:, :2], 0, limit)
        ix, iy = np.rint(p[:, :2] * SCALE).astype(int).T
        s = score[iy, ix].astype(float)
        s[~np.isfinite(s)] = -np.inf
        if not np.isfinite(s.max()):
            self.p = None
            return None, "miss"
        weight = np.exp((s - s.max()) / TEMPERATURE)
        weight /= weight.sum()
        # estimate from the heaviest cluster, not the mean of all (that would fall between two modes)
        # every 8th particle is a candidate centre; all pairs cost 20 CPU-minutes per 35 s clip
        near = np.linalg.norm(p[::8, None, :2] - p[None, :, :2], axis=2) <= GATE / 2
        mode = near[np.argmax(near @ weight)]
        self.pos = tuple(float(v) for v in np.average(p[mode, :2], axis=0, weights=weight[mode] + 1e-12))
        # systematic resampling
        index = np.searchsorted(np.cumsum(weight), (rng.random() + np.arange(n)) / n)
        self.p = p[np.minimum(index, n - 1)]
        rng.shuffle(self.p)  # so injection does not always replace the same end
        return self.pos, "ok" if np.hypot(*np.subtract(self.pos, z)) <= GATE else "outlier"


class Tracker:
    """Constant-velocity Kalman filter on (x, y) with a distance gate."""

    def __init__(self):
        self.kf = None
        self.bad = 0  # consecutive frames without an accepted detection
        self.last = None  # previous rejected detection
        self.agree = 0

    def _start(self, z):
        kf = cv2.KalmanFilter(4, 2)  # state x, y, vx, vy
        kf.transitionMatrix = np.array([[1, 0, 1, 0], [0, 1, 0, 1], [0, 0, 1, 0], [0, 0, 0, 1]], np.float32)
        kf.measurementMatrix = np.eye(2, 4, dtype=np.float32)
        kf.processNoiseCov = np.diag([4, 4, 25, 25]).astype(np.float32)
        kf.measurementNoiseCov = np.eye(2, dtype=np.float32) * 16
        kf.errorCovPost = np.eye(4, dtype=np.float32) * 100
        kf.statePost = np.array([[z[0]], [z[1]], [0], [0]], np.float32)
        self.kf, self.bad, self.last, self.agree = kf, 0, None, 0

    def update(self, z):
        """z is (x, y) or None. Return (filtered (x, y) or None, "ok" | "outlier" | "miss")."""
        if self.kf is None:
            if z is None:
                return None, "miss"
            self._start(z)
            return z, "ok"
        pred = self.kf.predict()[:2, 0]
        if z is not None and np.hypot(*(pred - z)) <= GATE:
            self.bad, self.last, self.agree = 0, None, 0
            state = self.kf.correct(np.array(z, np.float32).reshape(2, 1))
            return (float(state[0, 0]), float(state[1, 0])), "ok"
        self.bad += 1
        if z is None:
            self.last, self.agree = None, 0
        else:
            near = self.last is not None and np.hypot(*np.subtract(z, self.last)) <= GATE
            self.last, self.agree = z, self.agree + 1 if near else 1
        if self.agree >= CONFIRM or self.bad > MAX_REJECT:
            if z is None:
                self.kf = None  # lost: do not report a stale position
                return None, "miss"
            self._start(z)
            return z, "ok"
        state = self.kf.statePost.copy()
        state[2:] = 0  # hold still; coasting on a saccade velocity overshoots
        self.kf.statePost = state
        return (float(pred[0]), float(pred[1])), "miss" if z is None else "outlier"


def selftest():
    img = np.full((340, 560, 3), 150, np.uint8)
    cv2.circle(img, (300, 160), 70, (30, 30, 30), -1)
    cv2.circle(img, (330, 130), 10, (220, 220, 220), -1)  # glare
    cx, cy, r = detect(img)
    assert abs(cx - 300) < 6 and abs(cy - 160) < 6 and abs(r - 70) < 8, (cx, cy, r)
    assert detect(np.full((340, 560, 3), 150, np.uint8)) is None
    t = Tracker()
    for _ in range(10):
        t.update((100.0, 100.0))
    pos, status = t.update((400.0, 100.0))  # single outlier is ignored
    assert status == "outlier" and abs(pos[0] - 100) < 2, (pos, status)
    assert t.update((101.0, 100.0))[1] == "ok"
    for x in (180.0, 215.0, 240.0):  # a saccade is followed on the CONFIRM-th detection
        pos, status = t.update((x, 100.0))
    assert status == "ok" and pos == (240.0, 100.0), (pos, status)
    for _ in range(MAX_REJECT + 1):
        pos, status = t.update(None)
    assert pos is None and status == "miss", (pos, status)
    pf = ParticleTracker()
    for cx in (200, 200, 200, 230, 260, 260, 260, 260):  # follows a moving disk
        img[:] = 150
        cv2.circle(img, (cx, 160), 70, (30, 30, 30), -1)
        maps = score_map(img)
        pos, status = pf.update(detect(img, maps)[:2], maps[0])
    assert status == "ok" and abs(pos[0] - 260) < 8 and abs(pos[1] - 160) < 8, (pos, status)
    pos, status = pf.update((420.0, 160.0), maps[0])  # a false detection does not drag it away
    assert status == "outlier" and abs(pos[0] - 260) < 8, (pos, status)
    d = displacement([(10.0, 10.0), None, (13.0, 6.0)], (10.0, 10.0))
    assert tuple(d[2]) == (-3.0, 4.0) and np.isnan(d[1]).all(), d  # left and up positive
    assert np.isnan(displacement([None, None], (0, 0))).all() and roi_center((10, 20, 100, 60)) == (60, 50)
    print("selftest ok")


def read_frame(cap, flip):
    """cap.read(), turned upside down when the camera is mounted that way."""
    ok, frame = cap.read()
    return ok, cv2.flip(frame, 0) if ok and flip else frame


def default_roi(w, h):
    return tuple(int(f * s) for f, s in zip(ROI, (w, h, w, h)))


def check_roi(roi, w, h):
    """Raise ValueError if the ROI cannot be searched."""
    x, y, rw, rh = roi
    if rw < MIN_ROI or rh < MIN_ROI or x < 0 or y < 0 or x + rw > w or y + rh > h:
        raise ValueError(f"ROI {x},{y},{rw},{rh} does not fit the {w}x{h} frame (minimum side {MIN_ROI})")
    if rh <= 2 * RADII[1] * rw:
        raise ValueError(f"ROI {rw}x{rh} is too flat for the iris search: height must exceed {2 * RADII[1] * rw:.0f}")


def trajectory_image(roi_image, roi, path):
    """The whole path over the ROI image at 2x, blue (start) to red (end)."""
    x, y = roi[:2]
    canvas = cv2.resize(roi_image, None, fx=2, fy=2)
    colors = cv2.applyColorMap(np.linspace(0, 255, max(len(path), 1)).astype(np.uint8), cv2.COLORMAP_JET).reshape(-1, 3)  # OpenCV 5 drops the middle axis
    for i, (p0, p1) in enumerate(zip(path, path[1:])):
        if p0 and p1:
            a, b = ((int((px - x) * 2), int((py - y) * 2)) for px, py in (p0, p1))
            cv2.line(canvas, a, b, colors[i].tolist(), 1, cv2.LINE_AA)
    return canvas


def displacement(path, center):
    """Per frame (horizontal, vertical) distance in px from the eye centre (0, 0); NaN where lost.

    The subject's left and up are positive; the picture is a mirror, so their left is picture left.
    """
    xy = np.array([p if p else (np.nan, np.nan) for p in path], float).reshape(-1, 2)
    return (xy - center) * (-1, -1)


def roi_center(roi):
    x, y, w, h = roi
    return (x + w / 2, y + h / 2)


def write_distances(csv_file, series_file, path, center, fps, statuses):
    """Set the h_px, v_px columns of the CSV and redraw the time series, for this eye centre."""
    disp = displacement(path, center)
    csv_file, series_file = Path(csv_file), Path(series_file)
    with csv_file.open(newline="") as f:
        table = [row[:8] for row in csv.reader(f)]
    table[0] += ["h_px", "v_px"]
    for row, values in zip(table[1:], disp):
        row += [f"{v:.1f}" if np.isfinite(v) else "" for v in values]
    # build both files first: a failure must not leave the CSV and the graph with different centres
    csv_new, series_new = (f.with_name("new_" + f.name) for f in (csv_file, series_file))
    try:
        with csv_new.open("w", newline="") as f:
            csv.writer(f).writerows(table)
        plot_series(series_new, disp, fps, statuses)
        if series_file.exists() and not series_file.is_file():
            raise OSError(f"cannot write {series_file}")
        csv_new.replace(csv_file)
        series_new.replace(series_file)
    finally:
        csv_new.unlink(missing_ok=True)
        series_new.unlink(missing_ok=True)
    return disp


def plot_series(file, disp, fps, statuses):
    """Save horizontal and vertical distance against time."""
    from matplotlib.figure import Figure  # slow to import; Figure (not pyplot) is safe in a thread

    t = np.arange(len(disp)) / fps
    fig = Figure(figsize=(12, 6), dpi=130, layout="constrained")
    axes = fig.subplots(2, 1, sharex=True)
    for axis, values, name, color in zip(axes, disp.T, ("left (+) / right (-)", "up (+) / down (-)"),
                                         ("tab:blue", "tab:orange")):
        axis.plot(t, values, color=color, linewidth=1)
        axis.axhline(0, color="0.6", linewidth=0.8)
        for i, status in enumerate(statuses):
            if status != "ok":
                axis.axvspan(i / fps, (i + 1) / fps, color="tab:red" if status == "outlier" else "0.5", alpha=0.25, lw=0)
        axis.set_ylabel(f"{name}\ndistance (px)")
        axis.grid(alpha=0.3)
    axes[0].set_title("Iris movement from the eye centre (red: outlier, grey: not found)")
    axes[1].set_xlabel("Time (s)")
    fig.savefig(file)


def process(video, roi=None, method="kalman", out_root=None, write_video=True, show=False, progress=None,
            on_frame=None, center=None,
            flip=True):
    """Track one video and write the results. Used by the command line and by app.py.

    progress(done, total) may return False to cancel; then nothing is written and None is returned.
    on_frame(frame, path, hits, statuses) sees every frame as it is tracked, before anything is drawn on it.
    Raises ValueError (bad input) or OSError (cannot write).
    """
    video = Path(video)
    cap = cv2.VideoCapture(str(video))
    ok, frame = read_frame(cap, flip)
    if not ok:
        raise ValueError(f"cannot read {video}")
    h, w = frame.shape[:2]
    fps = cap.get(cv2.CAP_PROP_FPS) or 30
    total = int(cap.get(cv2.CAP_PROP_FRAME_COUNT))
    x, y, rw, rh = roi = tuple(roi) if roi else default_roi(w, h)
    check_roi(roi, w, h)
    center = tuple(center) if center else roi_center(roi)
    if not (0 <= center[0] <= w and 0 <= center[1] <= h):
        raise ValueError(f"eye centre {center} is outside the {w}x{h} frame")

    base = video.parent.parent if video.parent.name == "raw" else video.parent
    out = (Path(out_root) if out_root else base / "output") / video.stem
    out.mkdir(parents=True, exist_ok=True)
    video_out = out / f"tracked_{method}.mp4" if write_video else None
    csv_out = out / f"pupil_{method}.csv"
    png_out = out / f"trajectory_{method}.png"
    series_out = out / f"timeseries_{method}.png"
    # write under temporary names: a cancelled or failed run must not destroy earlier results
    csv_part = out / f"pupil_{method}.part.csv"
    video_part = out / f"tracked_{method}.part.mp4"
    canvas = frame[y:y + rh, x:x + rw].copy()
    writer = None
    if write_video:
        writer = cv2.VideoWriter(str(video_part), cv2.VideoWriter_fourcc(*"mp4v"), fps, (w, h))
        if not writer.isOpened():
            raise OSError(f"cannot write {video_out}")

    n = found = outliers = 0
    path, hits, statuses = [], [], []  # filtered (x, y), raw (x, y, r), per frame; frame pixels
    tracker = Tracker() if method == "kalman" else ParticleTracker()
    finished = False
    try:
        with csv_part.open("w", newline="") as f:
            rows = csv.writer(f)
            # x, y, radius_px: raw detection. kf_x, kf_y: filtered, use these for analysis.
            rows.writerow(["frame", "time_s", "x", "y", "radius_px", "kf_x", "kf_y", "status"])
            for frame, maps in scored_frames(cap, frame, roi, flip):
                hit = detect(None, maps)
                raw = (hit[0] + x, hit[1] + y) if hit else None
                # both filters work in ROI pixels
                z = hit[:2] if hit else None
                pos, status = tracker.update(z) if method == "kalman" else tracker.update(z, maps[0])
                pos = (pos[0] + x, pos[1] + y) if pos else None
                path.append(pos)
                hits.append((*raw, hit[2]) if hit else None)
                statuses.append(status)
                outliers += status == "outlier"
                row = [n, f"{n / fps:.3f}", "", "", "", "", "", status]
                if hit:
                    found += 1
                    row[2:5] = [f"{v:.1f}" for v in hits[-1]]
                if pos:
                    row[5:7] = [f"{v:.1f}" for v in pos]
                rows.writerow(row)
                n += 1
                if on_frame:
                    on_frame(frame, path, hits, statuses)
                if writer or show:
                    draw(frame, roi, hits[-1], status, path[-TRAIL:])
                    if writer:
                        writer.write(frame)
                    if show:
                        cv2.imshow("pupil", frame)
                        if cv2.waitKey(1) & 0xFF == ord("q"):
                            break
                if progress and progress(n, total) is False:
                    return None
        if not cv2.imwrite(str(png_out), trajectory_image(canvas, roi, path)):
            raise OSError(f"cannot write {png_out}")
        disp = write_distances(csv_part, series_out, path, center, fps, statuses)
        finished = True
    finally:
        cap.release()
        if writer:
            writer.release()
        if not finished:
            csv_part.unlink(missing_ok=True)
            video_part.unlink(missing_ok=True)
    csv_part.replace(csv_out)
    if writer:
        video_part.replace(video_out)
    return {"roi": roi, "fps": fps, "frames": n, "found": found, "outliers": outliers, "path": path,
            "hits": hits, "statuses": statuses, "disp": disp, "center": center, "video": video_out, "csv": csv_out, "png": png_out,
            "series": series_out}


def draw(frame, roi, hit, status, trail):
    x, y, rw, rh = roi
    if hit:
        color = (0, 255, 0) if status == "ok" else (0, 165, 255)
        cv2.circle(frame, (int(hit[0]), int(hit[1])), int(hit[2]), color, 2)
    if trail and trail[-1]:
        cv2.drawMarker(frame, (int(trail[-1][0]), int(trail[-1][1])), (0, 0, 255), cv2.MARKER_CROSS, 24, 2)
    for p0, p1 in zip(trail, trail[1:]):
        if p0 and p1:
            cv2.line(frame, (int(p0[0]), int(p0[1])), (int(p1[0]), int(p1[1])), (0, 255, 255), 2)
    cv2.rectangle(frame, (x, y), (x + rw, y + rh), (255, 255, 0), 2)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("video", nargs="?", type=Path)
    ap.add_argument("--roi", type=int, nargs=4, metavar=("X", "Y", "W", "H"), help="ROI in pixels")
    ap.add_argument("--center", type=float, nargs=2, metavar=("X", "Y"),
                    help="eye centre in pixels, the (0, 0) of h_px and v_px (default: middle of the ROI)")
    ap.add_argument("--no-flip", dest="flip", action="store_false",
                    help="do not turn the picture upside down (flipped by default; ROI and centre refer to the result)")
    ap.add_argument("--select", action="store_true", help="draw the ROI on the first frame")
    ap.add_argument("--show", action="store_true", help="live preview, q to quit")
    ap.add_argument("--out", type=Path, help="output root (default: data/output for videos in data/raw)")
    ap.add_argument("--filter", choices=("kalman", "pf"), default="kalman", help="pf = particle filter")
    ap.add_argument("--selftest", action="store_true")
    args = ap.parse_args()
    if args.selftest:
        return selftest()
    if not args.video:
        ap.error("video is required")

    roi = args.roi
    if args.select:
        cap = cv2.VideoCapture(str(args.video))
        ok, frame = read_frame(cap, args.flip)
        cap.release()
        if not ok:
            raise SystemExit(f"cannot read {args.video}")
        roi = cv2.selectROI("ROI, then Enter", frame, showCrosshair=False)
        cv2.destroyAllWindows()
    try:
        r = process(args.video, roi, args.filter, args.out, show=args.show, center=args.center,
                    flip=args.flip)
    except (ValueError, OSError) as error:
        raise SystemExit(str(error))
    print(f"found {r['found']}/{r['frames']} frames ({100 * r['found'] / max(r['frames'], 1):.1f}%), "
          f"{r['outliers']} outliers rejected\n{r['video']}\n{r['csv']}\n{r['png']}\n{r['series']}")


if __name__ == "__main__":
    main()
