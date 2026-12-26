#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the fixed-boot comparison using synthetic mode-5 records."""

import unittest

from gta4l_gpu_pacing import summarize


LOOP = """touch active loop 8 gaps=20 over34=3 p95=40000 mhz=465 gfx3d=465001 msel=465 mv=0
touch latch loop 8 rf=1:5/2:4/3:0/4:0/5:0/6+:1 misses=14 in_p95=218000 first=167500us first_n=4 first_g=330000/120000/180000/40000us
touch gpu loop 8 act_ws=140/14100us
"""
HOME = "touch frames loop 8 g=4 r=30000/60000/108000us l=40000/72000/138000us a=1/1/2400\n"


def sample(log):
    return summarize(log.splitlines(), 465, [8])


class TestPacing(unittest.TestCase):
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
