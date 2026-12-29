#!/bin/sh
# Starts the launcher. PySide6 (Qt for Python) comes from the system, or from PyPI into .venv the first time.
cd "$(dirname "$(readlink -f "$0")")" || exit 1
good() { "$1" -c 'import sys; assert sys.version_info >= (3, 10); import PySide6.QtWidgets' 2>/dev/null; }
command -v python3 >/dev/null || { echo "Python 3.10 or later is needed."; exit 1; }
for p in python3 .venv/bin/python; do good "$p" && exec "$p" launcher.py "$@"; done
echo "Getting PySide6 from PyPI into .venv (about 80 MB, only this once)..."
python3 -m venv .venv && .venv/bin/pip install -q "PySide6-Essentials>=6.7" && good .venv/bin/python && exec .venv/bin/python launcher.py "$@"
echo "That did not work. Install PySide6 with your package manager (pyside6, python3-pyside6) and start again."
exit 1
