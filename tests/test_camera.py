"""Clearing the camera's memory before connecting: it must never stop a connect.     python -m unittest discover tests"""
import os
import subprocess
import sys
import types
import unittest
from unittest import mock

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
from nikcontrol import camera  # noqa: E402
from nikcontrol.service import Service  # noqa: E402


class ClearMemory(unittest.TestCase):
    def run_with(self, **result):
        with mock.patch.object(camera.subprocess, "run", **result) as run:
            return camera.clear_memory(), run

    def test_sends_delete_all(self):
        answer = types.SimpleNamespace(stdout='{"ok":true,"operation":"0x90c3","response":"0x2001","values":[]}\n')
        got, run = self.run_with(return_value=answer)
        self.assertEqual((got["ok"], got["response"]), (True, "0x2001"))
        self.assertEqual(run.call_args[0][0][1:], ["mtp", "0x90C3", "0"])

    def test_a_refusal_is_reported_not_raised(self):
        got, _ = self.run_with(return_value=types.SimpleNamespace(stdout='{"ok":false,"operation":"0x90c3","response":"0x2019","values":[]}\n'))
        self.assertEqual((got["ok"], got["response"]), (False, "0x2019"))

    def test_a_stuck_or_missing_program_is_reported_not_raised(self):
        for problem in (subprocess.TimeoutExpired("nikcam", 20), FileNotFoundError("nikcam.exe"), None):
            got, _ = self.run_with(side_effect=problem) if problem else self.run_with(return_value=types.SimpleNamespace(stdout=""))
            self.assertFalse(got["ok"])
            self.assertTrue(got["error"])


class Zoom(unittest.TestCase):
    MONITOR, VIEWFINDER = [0, 256, 512, 1024, 2048], [0, 320, 640, 1280, 2560]

    def test_same_magnification_on_either_display(self):
        for a, b in ((self.MONITOR, self.VIEWFINDER), (self.VIEWFINDER, self.MONITOR)):
            for i, width in enumerate(a):
                self.assertEqual(camera.zoom_index(b, width), i)
                self.assertEqual(camera.zoom_index(a, width), i)

    def test_the_zoom_tool_takes_either_displays_widths(self):
        now = {"i": 0}
        cam = types.SimpleNamespace(is_open=True, live=False, choices=lambda n: {"index": now["i"], "choices": self.MONITOR},
                                    set=lambda n, i: now.update(i=i), label=lambda n: self.MONITOR[now["i"]])
        svc = Service(cam)
        self.assertEqual([svc.zoom(w) for w in (640, 512, 2560, 0)], [512, 512, 2048, 0])
        with self.assertRaises(camera.CameraError):
            svc.zoom(-1)

    def test_no_zoom_on_offer(self):
        self.assertEqual(camera.zoom_index([0], 0), 0)
        with self.assertRaises(camera.CameraError):
            camera.zoom_index([0], 640)


if __name__ == "__main__":
    unittest.main()
