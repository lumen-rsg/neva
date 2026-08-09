#!/usr/bin/env python3
"""Compatibility entry point for the canonical Neva QEMU test runner."""

from pathlib import Path
import os
import sys


runner = Path(__file__).resolve().with_name("test_runner.py")
os.execv(sys.executable, [sys.executable, str(runner), *sys.argv[1:]])
