# Pupil tracking desktop app (PyQt5)

Date: 2026-12-07. Status: approved in chat.

## Goal

Run `script/track_pupil.py` from a window instead of the command line, on the local PC.
Video of eyes never leaves the machine.

## Scope

One window:

- open a video, draw the ROI with the mouse on the picture
- choose Kalman or particle filter, run, see progress, cancel
- play and seek the original video with the circle, filtered position and trail (can be hidden) drawn on top; playback and tracking speed 0.25x to 2x
- x(t) and y(t) plot with axes, live while tracking; click to seek
- frame counts, export CSV (the trajectory image is written to disk, not shown)

## Structure

- `script/track_pupil.py`: the processing loop becomes `process(...)`, shared by the CLI and the app.
- `script/app.py`: the window. Processing runs in a separate process, followed by a `QThread`. Plots are painted with Qt (no new dependency).
- Results go to `data/output/<clip>/`, same names as the CLI.

## Errors

Unreadable video, ROI that does not fit, or output that cannot be written: shown in the window, no crash.

## Checks

- `track_pupil.py --selftest` passes; the CSV is byte-identical to the one before the refactor.
- `app.py --selftest` runs headless on a synthetic clip.
- Screenshot of the window reviewed.

## Not in this version

Fetching clips from the Luckfox (`/api/sessions`, `/files/`), installer, blink detection.
