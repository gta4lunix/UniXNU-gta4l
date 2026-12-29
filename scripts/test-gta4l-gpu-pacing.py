#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the fixed-boot comparison using synthetic mode-5 records."""

import unittest

from gta4l_gpu_pacing import fixed_weight_fps, gesture_weights, hardware_violations, parse_canvas, parse_window, summarize


LOOP = """touch active loop 8 gaps=20 over34=3 p95=40000 mhz=465 gfx3d=465001 msel=465 mv=0
touch latch loop 8 rf=1:5/2:4/3:0/4:0/5:0/6+:1 misses=14 in_p95=218000 first=167500us first_n=4 first_g=330000/120000/180000/40000us
touch gpu loop 8 act_ws=140/14100us
"""
HOME = "touch frames loop 8 g=4 r=30000/60000/108000us l=40000/72000/138000us a=1/1/2400\n"
MOTION = "touch motion loop 8 req=3 queue=1 fence=9 armed=1 unknown=0 late2=2 late5=6 ws=61/17000us kern=61/3300us\n"


def sample(log):
    return summarize(log.splitlines(), 465, [8])


class TestPacing(unittest.TestCase):
    def test_gestures_reconcile_intervals_counts_and_truncated_means(self):
        rows = [
            f"touch gesture loop 8 g={g} gaps={g} misses={g+1} ws_sum={n}/{n*17000+1}us kern_sum={n}/{n*3300}us\n"
            for g, n in enumerate((11, 14, 16, 20), 1)
        ]
        log = LOOP + MOTION + "".join(reversed(rows))
        result = sample(log)
        self.assertEqual(result["widgets FPS"], 20)
        self.assertAlmostEqual(result["home FPS"], 60 * 4 / 9)
        self.assertAlmostEqual(result["search ws ms"], 17 + 1/16000)
        self.assertEqual(result["back kern ms"], 3.3)
        for bad in (log + rows[0], log.replace(rows[1], ""), log.replace("g=3", "g=5"),
                    log.replace("gaps=1 ", "gaps=2 "), log.replace("misses=2 ", "misses=3 "),
                    log.replace("ws_sum=16/", "ws_sum=17/"), log.replace("kern_sum=11/36300", "kern_sum=11/36399"),
                    log.replace("ws_sum=11/", "ws_sum=0/"), log.replace(MOTION, "")):
            with self.assertRaises(ValueError):
                sample(bad)
        with self.assertRaisesRegex(ValueError, "incomplete gesture"):
            summarize((log + (LOOP + MOTION).replace("loop 8", "loop 9")).splitlines(), 465, [8, 9])

    def test_zero_gap_and_zero_job_gestures_are_missing_not_invalid(self):
        motion = "touch motion loop 8 req=3 queue=1 fence=9 armed=1 unknown=0 late2=2 late5=6 ws=61/17000us kern=61/3300us\n"
        rows = (
            "touch gesture loop 8 g=1 gaps=0 misses=0 ws_sum=1/17000us kern_sum=0/0us\n"
            "touch gesture loop 8 g=2 gaps=2 misses=3 ws_sum=20/340000us kern_sum=21/69300us\n"
            "touch gesture loop 8 g=3 gaps=3 misses=4 ws_sum=20/340000us kern_sum=20/66000us\n"
            "touch gesture loop 8 g=4 gaps=5 misses=7 ws_sum=20/340000us kern_sum=20/66000us\n"
        )
        result = sample(LOOP + motion + rows)
        self.assertIsNone(result["widgets FPS"])
        self.assertIsNone(result["widgets kern ms"])
        self.assertEqual(result["widgets ws ms"], 17)
        self.assertEqual(result["back kern ms"], 3.3)
        self.assertEqual(result["_samples"]["widgets FPS"], (0, 1))
        self.assertEqual(result["_samples"]["widgets ws ms"], (1, 1))
        for bad in (rows.replace("gaps=0 misses=0", "gaps=0 misses=1"),
                    rows.replace("ws_sum=1/17000us", "ws_sum=0/17000us"),
                    rows.replace("kern_sum=0/0us", "kern_sum=0/1us")):
            with self.assertRaises(ValueError):
                sample(LOOP + motion + bad)

    def test_selection_only_requires_explicit_unmeasured_logs(self):
        log = LOOP.replace("gfx3d=465001 msel=465 mv=0", "gfx3d=0 msel=0 mv=4")
        with self.assertRaises(ValueError):
            sample(log)
        self.assertEqual(summarize(log.splitlines(), 465, [8], selection_only=True)["swipe FPS"], 25)
        for bad in (LOOP, log.replace("mv=4", "mv=3"), log.replace("mhz=465", "mhz=745"),
                    log.replace("msel=0", "msel=465"), log.replace("gfx3d=0", "gfx3d=465000")):
            with self.assertRaises(ValueError):
                summarize(bad.splitlines(), 465, [8], selection_only=True)

    def test_motion_and_misses(self):
        result = sample(LOOP + MOTION)
        self.assertEqual(result["motion ws ms"], 17)
        self.assertEqual(result["miss fence"], 9)
        for old, new in (("fence=9", "fence=8"), ("late5=6", "late5=10"),
                         ("late2=2", "late2=7"), ("kern=61/3300us", "kern=0/0us")):
            with self.subTest(record=new), self.assertRaises(ValueError):
                sample(LOOP + MOTION.replace(old, new))
        with self.assertRaisesRegex(ValueError, "incomplete motion"):
            summarize((LOOP + MOTION + LOOP.replace("loop 8", "loop 9")).splitlines(), 465, [8, 9])

    def test_motion_work_and_sensitivity(self):
        result = sample(LOOP + MOTION.replace("kern=61/3300", "kern=60/3050"))
        self.assertEqual(result["CP ms per WS job"], 20)
        self.assertAlmostEqual(result["if <= 2ms FPS"], 600 / 22)
        self.assertAlmostEqual(result["if <= 5ms FPS"], 600 / 18)
        # Without a six-or-more bucket the skipped count must be exact.
        with self.assertRaisesRegex(ValueError, "refresh counts"):
            sample(LOOP.replace("6+:1", "6+:0"))

    def test_exact_misses_and_legacy_first(self):
        result = sample(LOOP)
        self.assertEqual(result["swipe FPS"], 25)
        self.assertEqual(result["first ms"], 167.5)
        self.assertNotIn("home large ms", result)

    def test_two_small_redraws_do_not_change_original_metric(self):
        result = sample(LOOP + HOME)
        self.assertEqual(result["home tiny %"], 100)
        self.assertEqual(result["home first ms"], 40)
        self.assertEqual(result["home request ms"], 108)
        self.assertEqual(result["home large ms"], 138)
        self.assertEqual(result["first ms"], 167.5)

    def test_unknown_and_pre_touch_requests_are_not_responses(self):
        frames = HOME.replace("30000/60000", "-100/2147483647").replace("1/1/2400", "2400/2400/0")
        result = sample(LOOP + frames)
        self.assertEqual(result["home observed"], 0)
        self.assertNotIn("home large ms", result)

    def test_hardware_gate_rejects_recovery_fault_timeout_and_fallback(self):
        clean = [
            "GTA4L-GPU g6 metal present t=40 frames=1 timeouts=0 recovered=0 busy=0\n",
            "GTA4L-GPU g6 metal flip async t=40 flips=1 gpu_timeouts=0 latch_timeouts=0 fails=0\n",
            "GTA4L-GPU g6 metal clock t=40 raises=1 fails=0\n",
            "GTA4L-GPU g6 metal gpu t=40 vmf0/0 rej0\n",
            "GTA4L-R1 reset recovery=1\n",
        ]
        self.assertEqual(hardware_violations(clean), [])
        bad = [
            "[adreno recovery] hang #1 us=1 fence=9 reason=0 cp-st=0 hook=1\n",
            "GTA4L-GPU g6 restart #1 completed=9 halt=0x0 zap=0\n",
            "GTA4L-GPU g6 present: GPU recovery after copy-back fence=8 had retired; not this job's, presentation stays on\n",
            "GTA4L-GPU g6 metal present t=40 frames=1 timeouts=1 recovered=0\n",
            "GTA4L-GPU g6 metal present t=40 frames=1 timeouts=0 recovered=1\n",
            "GTA4L-GPU g6 metal flip async t=40 gpu_timeouts=1 latch_timeouts=0 fails=0\n",
            "GTA4L-GPU g6 metal clock t=40 raises=1 fails=1\n",
            "GTA4L-GPU g6 metal gpu t=40 vmf1/0 rej0\n",
            "GTA4L-GPU g6 cp rbbm-status=1 hw-fault=00000001\n",
            "GTA4L-GPU g6 present flip off: fallback from flip\n",
        ]
        for line in bad:
            with self.subTest(line=line.strip()):
                self.assertEqual(len(hardware_violations([line])), 1)
        self.assertEqual(len(hardware_violations(bad)), len(bad))

    def test_pooled_metrics_and_fixed_gesture_weights(self):
        loop9 = (LOOP.replace("loop 8", "loop 9")
                 .replace("rf=1:5/2:4/3:0/4:0/5:0/6+:1 misses=14", "rf=1:2/2:0/3:0/4:0/5:0/6+:2 misses=10")
                 .replace("gaps=20 over34=3", "gaps=12 over34=0"))
        motion9 = ("touch motion loop 9 req=1 queue=0 fence=8 armed=1 unknown=0 late2=1 late5=3 "
                   "ws=20/10000us kern=20/4000us\n")
        result = summarize((LOOP + MOTION + loop9 + motion9).splitlines(), 465, [8, 9])
        self.assertAlmostEqual(result["pooled FPS"], 60 * 14 / 38)
        self.assertAlmostEqual(result["pooled if <= 2ms FPS"], 60 * 14 / 35)
        self.assertAlmostEqual(result["pooled if <= 5ms FPS"], 60 * 14 / 29)
        self.assertAlmostEqual(result["pooled WS ms/interval"], (61 * 17000 + 20 * 10000) / 14000)
        self.assertAlmostEqual(result["pooled K ms/interval"], (61 * 3300 + 20 * 4000) / 14000)
        self.assertAlmostEqual(result["pooled CP ms/job"], (61 * 20300 + 20 * 14000) / 81000)
        control = {"_gestures": {
            1: {"gaps": 2, "misses": 1}, 2: {"gaps": 1, "misses": 3},
            3: {"gaps": 4, "misses": 1}, 4: {"gaps": 1, "misses": 1},
        }}
        test = {"_gestures": {
            1: {"gaps": 3, "misses": 0}, 2: {"gaps": 2, "misses": 2},
            3: {"gaps": 1, "misses": 4}, 4: {"gaps": 1, "misses": 1},
        }}
        weights = gesture_weights(control)
        self.assertEqual(weights, {1: 3, 2: 4, 3: 5, 4: 2})
        expected = (3 * 60 + 4 * 60 * 2 / 4 + 5 * 60 * 1 / 5 + 2 * 60 * 1 / 2) / 14
        self.assertAlmostEqual(fixed_weight_fps(test, weights), expected)
        self.assertAlmostEqual(fixed_weight_fps(control, weights), 60 * 8 / 14)
        self.assertIsNone(gesture_weights({"_gestures": {1: {"gaps": 0, "misses": 0}}}))
        self.assertIsNone(fixed_weight_fps(test, {}))

    def test_parse_window(self):
        self.assertEqual(list(parse_window("50:63")), list(range(50, 64)))
        self.assertEqual(list(parse_window("8:21")), list(range(8, 22)))
        for bad in ("8", "a:9", "-1:5", "9:8"):
            with self.assertRaises(ValueError):
                parse_window(bad)

    def test_home_threshold_scales_with_canvas(self):
        frames = HOME.replace("a=1/1/2400", "a=1/1/600")
        self.assertNotIn("home large ms", sample(LOOP + frames))
        zoom = summarize((LOOP + frames).splitlines(), 465, [8], canvas_pixels=parse_canvas("840x1400"))
        self.assertEqual(zoom["home observed"], 1)
        self.assertEqual(zoom["home large ms"], 138)
        small = frames.replace("a=1/1/600", "a=1/1/500")
        self.assertEqual(summarize((LOOP + small).splitlines(), 465, [8],
                                   canvas_pixels=840 * 1400).get("home observed", 0), 0)
        self.assertEqual(parse_canvas("840x1400"), 1_176_000)
        for bad in ("840", "0x1400", "840X", "a x b"):
            with self.assertRaises(ValueError):
                parse_canvas(bad)

    def test_invalid_data_cannot_shrink_window(self):
        for old, new in (("msel=465", ""), ("mv=0", "mv=1"), ("gfx3d=465001", "gfx3d=19200"),
                         ("first_n=4", "first_n=3"), ("first=167500", "first=100"),
                         ("misses=14", "misses=0"), ("act_ws=140", "act_ws=0")):
            with self.subTest(old=old), self.assertRaises(ValueError):
                sample(LOOP.replace(old, new))
        for log in (LOOP + LOOP, LOOP + HOME * 2, LOOP + HOME.replace("1/1/2400", "1/1")):
            with self.assertRaises(ValueError):
                sample(log)
        with self.assertRaisesRegex(ValueError, "loop 9"):
            summarize(LOOP.splitlines(), 465, [8, 9])


if __name__ == "__main__":
    unittest.main()
