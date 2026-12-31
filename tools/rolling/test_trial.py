import copy
import json
from pathlib import Path
import tempfile
import tomllib
from types import SimpleNamespace
import unittest

from summary import feedback, group, percentiles, summarize
from trial import config, snapshot, verify


class Trial(unittest.TestCase):
    def setUp(self):
        self.counters = dict(budget_ms=1, delayed=0, fallbacks=0, bypasses=0)
        self.plan = SimpleNamespace(output="DP-1", model="panel", app_id="test", role="subsurface",
                                    vrr=False, late_ms=0, hdr={}, white=40, seconds=45, results="test",
                                    require_majority=None)
        self.surface = dict(surface_id=12, role="subsurface", width=3840, height=2160)
        settings = tomllib.loads(config(self.plan))
        self.responses = {
            "outputs": [dict(name="DP-1", model="panel", enabled=True, powered=True, focused=True,
                             scale=1.5, hdr_active=True, adaptive_sync=False, direct_scanout=dict(active=False),
                             modes=[dict(current=True, width=3840, height=2160, refresh_mhz=239990)])],
            "input.cursor": settings["input"]["cursor"],
            "output.DP-1": settings["output"]["DP-1"],
            "color": dict(outputs=[dict(name="DP-1", hdr_active=True, sdr_white=40)],
                          surfaces=[dict(id="win", app_id="test", buffers=[self.surface])]),
            "focused-window": dict(id="win", app_id="test", focused=True, pid=23, output="DP-1"),
            "tearing": dict(outputs=[dict(name="DP-1")]),
        }
        timings = dict(events=9000, samples=4096, interval_ms=dict(p50=5))
        child = dict(self.surface, buffers=timings)
        self.window = dict(id="win", app_id="test", captured_presents=0, buffers=dict(events=0),
                           subsurfaces=[child])
        self.output = dict(name="DP-1", refresh_mhz=239990, presentations=timings, vrr_presents=0,
                           hdr_presents=9000, scanout_commits=0, invalid_timestamps=0, captured_presents=0,
                           hardware_cursor_presents=50, software_cursor_presents=0, discarded=2)
        self.report = dict(active=False, stop_reason="requested", elapsed_ms=45000,
                           window=self.window, output=self.output)
        self.state = self.capture()
        self.sample = dict(diag=self.report, before=self.state, after=self.state, kernel="test", pci="pci",
                           plan=vars(self.plan), exe="test", libraries=[], cost=dict(
                               compositor_cpu_s=2, gpu_busy_percent=[10, 20], gpu_power_uw=[]))

    def capture(self):
        def query(cmd, *args):
            return dict(value=self.responses[args[0]]) if cmd == "config-get" else self.responses[cmd]
        return snapshot(query, self.plan, 23)

    def test_root_vrr_bypass(self):
        self.plan.role = self.surface["role"] = "root"
        self.plan.vrr = True
        self.plan.late_ms = 1
        self.responses["outputs"][0].update(adaptive_sync=True, late_composition=self.counters)
        self.window["buffers"] = self.window["subsurfaces"].pop()["buffers"]
        self.output["vrr_presents"] = self.output["presentations"]["events"]
        before = self.capture()
        after = copy.deepcopy(before)
        with self.assertRaises(ValueError):
            verify(self.plan, before, after, self.report)
        after["output"]["late_composition"]["bypasses"] = 9000
        verify(self.plan, before, after, self.report)
        after["output"]["late_composition"]["delayed"] = 1
        with self.assertRaises(ValueError):
            verify(self.plan, before, after, self.report)

    def test_count_effective_scheduling_decisions(self):
        self.plan.late_ms = 1
        self.responses["outputs"][0]["late_composition"] = self.counters
        before = self.capture()
        after = copy.deepcopy(before)
        counters = after["output"]["late_composition"]
        self.plan.require_majority = "delayed"
        counters.update(delayed=1, fallbacks=7680)
        with self.assertRaises(ValueError):
            verify(self.plan, before, after, self.report)
        self.plan.require_majority = "fallbacks"
        verify(self.plan, before, after, self.report)
        counters.update(delayed=4000, fallbacks=4000)
        with self.assertRaises(ValueError):
            verify(self.plan, before, after, self.report)
        counters.update(delayed=4001)
        self.plan.require_majority = "delayed"
        verify(self.plan, before, after, self.report)
        counters.update(bypasses=-1)
        with self.assertRaises(ValueError):
            verify(self.plan, before, after, self.report)

    def test_child_and_summary(self):
        verify(self.plan, self.state, self.state, self.report)
        row = summarize(self.sample)
        self.assertEqual(row["commits_per_s"], 200)
        self.assertEqual(row["buffer_intervals"], 4096)
        self.assertIsNone(row["distinct_fps"])
        self.assertEqual(row["gpu_busy_percent"], 15)
        self.assertIsNone(row["gpu_power_w"])
        with tempfile.TemporaryDirectory(dir=Path(__file__).parent) as root:
            paths = [Path(root) / str(i) for i in range(3)]
            for i, path in enumerate(paths):
                self.sample["exe"] = "A" if i < 2 else "B"
                path.write_text(json.dumps(self.sample))
            self.assertEqual([g["count"] for g in group(paths + paths)], [2, 1])

    def test_feedback(self):
        records = [b"feedback 1 2 1 0", b"feedback 1000000 4000000 1 3",
                   b"feedback 2000000 4000000 1 3", b"feedback 5000000 9000000 2 7",
                   b"feedback 6000000 0 0 0", b"feedback 9000000 14000000 3 7"]
        row = feedback(records, 1000000, 11000000)
        self.assertEqual(row["feedback_presented"], 3)
        self.assertEqual(row["feedback_discarded"], 1)
        self.assertEqual(row["distinct_fps"], 200)
        self.assertEqual(row["commit_to_presentation_ms"], dict(p50=3, p95=4, p99=4))
        self.assertEqual(row["distinct_interval_ms"]["p99"], 5)
        self.assertIn("p99.9", percentiles(range(10000)))
        with tempfile.TemporaryDirectory(dir=Path(__file__).parent) as root:
            self.plan.app_id = "rolling-feedback"
            self.sample.update(start_ns=1000000, end_ns=11000000)
            path = Path(root) / "sample.json"
            path.write_text(json.dumps(self.sample))
            path.with_name("client.log").write_bytes(b"\n".join(records))
            result, = group([path])
            self.assertEqual(result["variation"]["commit_to_presentation_ms.p50"]["min"], 3)
        for invalid in (b"feedback 2 1 0 0", b"feedback 1 NaN 5 1"):
            with self.assertRaises(ValueError):
                feedback(records + [invalid], 1, 11000000)

    def test_reject_invalid_output(self):
        for field, value in dict(scanout_commits=1, vrr_presents=1, name="DP-2", captured_presents=1,
                                 invalid_timestamps=1, hdr_presents=0, refresh_mhz=120000).items():
            with self.subTest(field=field), self.assertRaises(ValueError):
                verify(self.plan, self.state, self.state, dict(self.report, output={**self.output, field: value}))

    def test_reject_changed_target(self):
        for field, value in dict(app_id="other", pid=10, focused=False, output="DP-2").items():
            window = self.responses["focused-window"]
            previous = window[field]
            window[field] = value
            with self.subTest(field=field), self.assertRaises(ValueError):
                self.capture()
            window[field] = previous
        after = copy.deepcopy(self.state)
        after["surface"]["surface_id"] = 54
        with self.assertRaises(ValueError):
            verify(self.plan, self.state, after, self.report)
        self.responses["color"]["surfaces"][0]["buffers"].append(dict(self.surface))
        with self.assertRaises(ValueError):
            self.capture()

    def test_experiments(self):
        self.assertNotIn("max_render_time", self.responses["output.DP-1"])
        self.plan.late_ms = 2
        self.plan.hdr = dict(max=500, max_fall=300)
        setting = tomllib.loads(config(self.plan))["output"]["DP-1"]
        self.assertEqual(setting["hdr_max_average_luminance"], 300)
        with self.assertRaises(ValueError):
            self.capture()
        self.responses["outputs"][0]["late_composition"] = dict(self.counters, budget_ms=2)
        with self.assertRaises(ValueError):
            self.capture()
        self.responses["color"]["outputs"][0]["hdr_luminance"] = dict(
            max=500, max_fall=300, source=dict(max="config", max_fall="config"))
        before = self.capture()
        with self.assertRaises(ValueError):
            verify(self.plan, before, before, self.report)
        after = copy.deepcopy(before)
        after["output"]["late_composition"]["delayed"] = 20
        verify(self.plan, before, after, self.report)


if __name__ == "__main__":
    unittest.main()
