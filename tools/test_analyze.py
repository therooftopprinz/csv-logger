#!/usr/bin/env python3
"""python3 tools/test_analyze.py  (no dependencies)"""
import os
import tempfile
import unittest

import analyze


def write(d, name, text):
    with open(os.path.join(d, name), "w") as f:
        f.write(text)


class AnalyzeTest(unittest.TestCase):
    def test_load_merges_files_and_drops_repeats(self):
        with tempfile.TemporaryDirectory() as d:
            write(d, "rov_cfg.5.log.000", "boot_us,mod\n1,A\n2,B\n")
            write(d, "rov_cfg.5.log.001", "boot_us,mod\n2,B\n4,C\n")  # the repeated row of an on_change rotation
            write(d, "rov_cfg.5.log.002", "boot_us,mod\n4,C\n9,D\n10,E")  # power cut: no newline at the end
            s = analyze.load(d)[("rov", "cfg", 5)]
            self.assertEqual(s["header"], ["boot_us", "mod"])
            self.assertEqual([r[0] for r in s["rows"]], ["1", "2", "4", "9"])

    def test_delta_and_stages(self):
        with tempfile.TemporaryDirectory() as d:
            write(d, "rov_c6_tx.1.log.000", "boot_us,air_pkt,dropped_tx_queue\n0,100,0\n1000000,1100,3\n")
            write(d, "gnd_c6_rx.1.log.000", "boot_us,air_pkt,dropped_filter_mismatched\n0,50,0\n1000000,1030,5\n")
            write(d, "gnd_l3_radio_stat.1.log.000", "boot_us,radio_fcs_err_pkt\n0,0\n1000000,4\n")
            r = analyze.stages(analyze.load(d), "rov", "gnd", 0, 1000000)
            self.assertEqual(r["on_air"], 1000)
            self.assertEqual(r["air_loss"], 1000 - (980 - 5) + 4)
            self.assertEqual(r["drops"], {"rov c6_tx.dropped_tx_queue": 3})

    def test_wall_offset(self):
        with tempfile.TemporaryDirectory() as d:
            write(d, "gnd_krono.2.log.000", "boot_us,wall_us,synced\n10,1000010,0\n20,5000020,1\n30,5000031,1\n")
            self.assertEqual(analyze.wall_offset(analyze.load(d), "gnd"), 5000000.5)

    def test_golden_files_load(self):
        here = os.path.dirname(os.path.abspath(__file__))
        golden = os.path.join(here, "..", "tests", "golden", "expected")
        with tempfile.TemporaryDirectory() as d:
            for name in os.listdir(golden):
                os.symlink(os.path.join(golden, name), os.path.join(d, "rov_" + name))
            streams = analyze.load(d)
            self.assertEqual(len(streams[("rov", "stream_a", 9)]["rows"]), 6)
            self.assertEqual([r[1] for r in streams[("rov", "stream_b", 9)]["rows"]], ["A", "B", "C"])


if __name__ == "__main__":
    unittest.main()
