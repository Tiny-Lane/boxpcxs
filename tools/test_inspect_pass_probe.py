"""Offline fixtures for the recorder's existing sidecars and BMP wire format."""

from pathlib import Path
import struct
from tempfile import TemporaryDirectory
import unittest

from inspect_pass_probe import inspect


META = ("probe-retire seq=0 present=8722 phase=command-list-close native-list=0xA1 list-id=87 recording=106 "
        "submissions=1 submit-scene=84 submit-present=8722 queue=0xB1 token=17441 fence=00C1 value=45027 "
        "completed=45045")
COLOR = ("seq=0 present=8722 tag=gb_rt0 size=320x180 nz=0.0100 viewFmt=29 saved=1 "
         "source-resource=0xD1 subresource=0")
DEPTH = ("seq=0 present=8722 tag=gb_depth size=320x180 nz=0.0999 viewFmt=20 saved=1 "
         "source-resource=0xD2 subresource=1")
PRESENT = "present present=8722 confirmed-scene=84 confirmed-present=8722 queue=00B1 tokens=0/17441 hr=0x00000000"
RECORD = ("gbuffer-record present=8722 snap=0 native-list=00A1 list-id=87 recording=106 "
          "snapshot=command-list-close rt0-resource=00D1 depth-resource=00D2 depthSubresource=1")
SUBMIT = ("gbuffer-submit present=8722 snap=0 submit-scene=84 submit-present=8722 queue=00B1 "
          "token=17441 matched=1 fence=0xC1 value=45027")


class ProbeEvidence(unittest.TestCase):
    def setUp(self):
        temp = TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        header = bytearray(54)
        struct.pack_into("<2sIIIIiiHHI", header, 0, b"BM", 58, 0, 54, 40, 1, -1, 1, 24, 0)
        for tag in ("gb_rt0", "gb_depth"):
            (self.root / f"pass_f0084_s00_{tag}.bmp").write_bytes(header + bytes(4))

    def report(self, probes=(DEPTH, COLOR, META), sidecar=(PRESENT, RECORD, SUBMIT)):
        (self.root / "capture_f0084.txt").write_text("\n".join(sidecar), encoding="utf-8")
        (self.root / "pass_probe_f0084.txt").write_text("\n".join(probes), encoding="utf-8")
        return inspect(self.root, 84)

    def test_correlates_even_when_completion_records_arrive_out_of_order(self):
        p, = self.report()["probes"]
        self.assertTrue(p["present_matched"], p)
        self.assertEqual(p["same_gbuffer_close_snap"], 0)
        self.assertEqual({t["tag"] for t in p["targets"]}, {"gb_rt0", "gb_depth"})

    def test_old_or_missing_evidence_remains_unknown(self):
        self.assertFalse(self.report((COLOR, DEPTH))["probes"][0]["present_matched"])
        r = self.report(probes=())
        self.assertEqual((r["present_confirmations"], r["gbuffer_records"], r["probes"]), (1, 1, []))
        self.assertFalse(self.report(sidecar=(RECORD, SUBMIT))["probes"][0]["present_matched"])

    def test_replay_device_removal_unfinished_or_nonunique_capture(self):
        for original, wrong in (("submissions=1", "submissions=2"), ("submissions=1", "submissions=0"),
                                ("completed=45045", "completed=18446744073709551615"),
                                ("completed=45045", "completed=45026"), ("submit-scene=84", "submit-scene=83"),
                                ("submit-present=8722", "submit-present=8723"), ("token=17441", "token=0"),
                                ("fence=00C1", "fence=0000")):
            with self.subTest(wrong=wrong):
                self.assertFalse(self.report((COLOR, META.replace(original, wrong)))["probes"][0]["present_matched"])
        self.assertFalse(self.report((COLOR, COLOR, META))["probes"][0]["present_matched"])
        self.assertFalse(self.report((COLOR, META, META))["probes"][0]["present_matched"])
        self.assertFalse(self.report((COLOR, META, "probe-retire seq=?"))["probes"][0]["present_matched"])
        self.assertTrue(all(not p["present_matched"] for p in
                            self.report((META, COLOR, COLOR.replace("8722", "8723")))["probes"]))

    def test_mismatched_present_identity_never_matches(self):
        for old, new in (("hr=0x00000000", "hr=0x887a0005"), ("tokens=0/17441", "tokens=0/17442"),
                         ("queue=00B1", "queue=00B2"), ("confirmed-present=8722", "confirmed-present=8723")):
            with self.subTest(new=new):
                self.assertFalse(self.report(sidecar=(PRESENT.replace(old, new), RECORD, SUBMIT))
                                 ["probes"][0]["present_matched"])
        self.assertFalse(self.report(sidecar=(PRESENT, PRESENT))["probes"][0]["present_matched"])

    def test_same_pointer_does_not_link_reused_recording_or_different_subresource(self):
        for old, new in (("recording=106", "recording=107"), ("depthSubresource=1", "depthSubresource=0"),
                         ("rt0-resource=00D1", "rt0-resource=00D2"), ("list-id=87", "list-id=88")):
            with self.subTest(new=new):
                p, = self.report(sidecar=(PRESENT, RECORD.replace(old, new), SUBMIT))["probes"]
                self.assertTrue(p["present_matched"])
                self.assertIsNone(p["same_gbuffer_close_snap"])
        p, = self.report(sidecar=(PRESENT, RECORD, SUBMIT.replace("45027", "45028")))["probes"]
        self.assertIsNone(p["same_gbuffer_close_snap"])

    def test_truncated_or_absent_bitmap_is_not_a_readback(self):
        img = self.root / "pass_f0084_s00_gb_rt0.bmp"
        img.write_bytes(img.read_bytes()[:-1])
        self.assertFalse(self.report()["probes"][0]["present_matched"])
        img.unlink()
        self.assertFalse(self.report()["probes"][0]["present_matched"])

    def test_generic_hdr_output_is_not_a_geometry_or_gi_pass(self):
        original = self.root / "pass_f0084_s00_gb_rt0.bmp"
        (self.root / "pass_f0084_s00_hdr_rt.bmp").write_bytes(original.read_bytes())
        p, = self.report((META, COLOR.replace("gb_rt0", "hdr_rt")))["probes"]
        self.assertTrue(p["present_matched"])
        self.assertIsNone(p["same_gbuffer_close_snap"])


if __name__ == "__main__":
    unittest.main()
