@echo off
rem Build dist\PupilTracker.exe. Run on Windows, in this folder, with Python 3.10-3.12.
python -m pip install -r requirements-build.txt || exit /b 1
python -m PyInstaller --noconfirm --onefile --windowed --name PupilTracker --add-data "assets;assets" app.py
