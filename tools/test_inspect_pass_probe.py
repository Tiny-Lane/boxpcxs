"""Offline fixtures for the recorder's existing sidecars and BMP wire format."""

from pathlib import Path
import struct
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

from inspect_pass_probe import TAGS, inspect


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

    def report(self, probes=(DEPTH, COLOR, META), sidecar=(PRESENT, RECORD, SUBMIT),
               require_frame_chain=False, require_external_pair=False):
        (self.root / "capture_f0084.txt").write_text("\n".join(sidecar), encoding="utf-8")
        (self.root / "pass_probe_f0084.txt").write_text("\n".join(probes), encoding="utf-8")
        return inspect(self.root, 84, require_frame_chain, require_external_pair)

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

    def test_optional_frame_chain_needs_distinct_paired_reads_and_complete_confirmed_planes(self):
        def target(tag, seq, resource):
            return COLOR.replace("gb_rt0", tag).replace("seq=0", f"seq={seq}").replace("0xD1", resource)

        data = bytearray(54 + 64 * 3 * 36)
        struct.pack_into("<2sIIIIiiHHI", data, 0, b"BM", len(data), 0, 54, 40, 64, -36, 1, 24, 0)
        for seq, tag in ((0, "gb_rt0"), (0, "gb_depth"), (1, "fsr_in"), (1, "fsr_out"), (2, "fsr_out")):
            (self.root / f"pass_f0084_s{seq:02}_{tag}.bmp").write_bytes(data)
        post = META.replace("command-list-close", "external-upscale-post").replace("seq=0", "seq=1")
        before, after = target("fsr_in", 1, "0xEA"), target("fsr_out", 1, "0xEB")
        base = (COLOR, DEPTH, META, before, after, post)
        planes = []
        for i in range(3):
            (self.root / f"scene_f0084_p8722_color{i}.bmp").write_bytes(data)
            planes.append(f"present-readback present=8722 plane={i} size=320x180 saved=1 "
                          f"expectedBytes={len(data)} writtenBytes={len(data)} actualBytes={len(data)} status=ok")
        side = (PRESENT.replace("tokens=0/", "tokens=17441/"), RECORD, SUBMIT, *planes)
        self.assertNotIn("frame_chain", self.report(base, side))
        chain = self.report(base, side, True)["frame_chain"]
        self.assertTrue(chain["complete"], chain)
        self.assertEqual((chain["gbuffer_seqs"], chain["external_seqs"], chain["planes"]), ([0], [1], [0, 1, 2]))
        for probes in ((COLOR, DEPTH, META), base[1:], (*base[:4], after.replace("0xEB", "0xEA"), post),
                       (*base[:4], post, after.replace("seq=1", "seq=2"), post.replace("seq=1", "seq=2"))):
            self.assertFalse(self.report(probes, side, True)["frame_chain"]["complete"])
        # Extra channels are not currently emitted. If a future recorder adds
        # one, it must neither rescue an aliased pair nor invalidate a real pair.
        with patch.dict(TAGS, {"external-upscale-post": TAGS["external-upscale-post"] | {"extra"}}):
            (self.root / "pass_f0084_s01_extra.bmp").write_bytes(data)
            extra = target("extra", 1, "0xEC")
            self.assertTrue(self.report((*base, extra), side, True)["frame_chain"]["complete"])
            self.assertFalse(self.report((*base[:4], after.replace("0xEB", "0xEA"), post, extra),
                                         side, True)["frame_chain"]["complete"])
        for records in (side[:-1], (*side, planes[2]), (*side[:-1], planes[2].replace("status=ok", "status=short")),
                        (*side[:-1], planes[2].replace(f"actualBytes={len(data)}", "actualBytes=57")),
                        (PRESENT, *side[1:])):
            self.assertFalse(self.report(base, records, True)["frame_chain"]["complete"])
        (self.root / "scene_f0084_p8722_color0.bmp").write_bytes(data[:-1])
        self.assertFalse(self.report(base, side, True)["frame_chain"]["complete"])


    def test_interval_tagged_external_pair_needs_no_gbuffer_and_does_not_join_preview_ordinal(self):
        data = bytearray(54 + 64 * 3 * 36)
        struct.pack_into("<2sIIIIiiHHI", data, 0, b"BM", len(data), 0, 54, 40, 64, -36, 1, 24, 0)
        post = (META.replace("seq=0", "schema=2 scene=84 seq=10")
                    .replace("command-list-close", "external-upscale-post"))
        incoming = (COLOR.replace("seq=0", "seq=10 schema=2 scene=84 phase=external-upscale-post")
                         .replace("gb_rt0", "fsr_in").replace("0xD1", "0xE1"))
        outgoing = incoming.replace("fsr_in", "fsr_out").replace("0xE1", "0xE2")
        for tag in ("fsr_in", "fsr_out"):
            (self.root / f"pass_f0084_p8722_s10_{tag}.bmp").write_bytes(data)
        planes = []
        for i in (0, 2):
            (self.root / f"scene_f0084_p8722_color{i}.bmp").write_bytes(data)
            (self.root / f"frame_000084_p{i}.bmp").write_bytes(data)
            planes.append(f"present-readback present=8722 plane={i} size=320x180 saved=1 "
                          f"expectedBytes={len(data)} writtenBytes={len(data)} actualBytes={len(data)} status=ok")
        confirmed = PRESENT.replace("tokens=0/17441", "tokens=17441/0")
        report = self.report((post, outgoing, incoming), (confirmed, *planes), require_external_pair=True)
        self.assertEqual(report["scene_3d_ordinal"], 84)
        self.assertEqual(report["frame_chain"]["presentx_interval"], 8722)
        self.assertTrue(report["frame_chain"]["complete"], report)
        self.assertEqual(report["frame_chain"]["external_seqs"], [10])
        self.assertEqual(report["frame_chain"]["planes"], [0, 2])
        self.assertEqual(report["probes"][0]["targets"][0]["file"], "pass_f0084_p8722_s10_fsr_out.bmp")
        old_preview = report["frame_chain"]["plane_previews"][2]
        self.assertIsNone(old_preview["presenter_output_color_space"])
        self.assertIsNone(old_preview["presenter_hdr_route"])
        # The same valid BMP and RGB10 format can label either SDR or PQ.
        # Infer neither from its 8-bit pixel values or its resource format.
        preview = planes[1] + " format=24 preview=64x36 preview-encoding=rgb8-preview"
        for cs, hdr in ((0, False), (12, True), (0xFFFFFFFF, False)):
            side = (confirmed, planes[0], f"{preview} presenter-output-cs={cs} presenter-hdr-route={int(hdr)}")
            chain = self.report((post, incoming, outgoing), side, require_external_pair=True)["frame_chain"]
            self.assertTrue(chain["complete"], chain)
            self.assertEqual(chain["plane_previews"][2], {
                "size": "64x36", "encoding": "rgb8-preview", "resource_format": 24,
                "presenter_output_color_space": None if cs == 0xFFFFFFFF else cs,
                "presenter_hdr_route": None if cs == 0xFFFFFFFF else hdr,
            })
        wrong_preview = (confirmed, planes[0], preview.replace("64x36", "63x35"))
        self.assertFalse(self.report((post, incoming, outgoing), wrong_preview,
                                     require_external_pair=True)["frame_chain"]["complete"])

        for invalid in ((post, incoming),                         # not a pair
                        (post, incoming, outgoing, outgoing),     # duplicate output
                        (post, incoming, outgoing.replace("0xE2", "0xE1")),  # aliases input
                        (post, incoming, outgoing.replace("scene=84", "scene=85")),
                        (post, incoming, outgoing.replace("schema=2 ", "")),
                        (post, incoming, outgoing.replace("phase=external-upscale-post", "phase=command-list-close")),
                        (post.replace("seq=10", "seq=9"), incoming.replace("seq=10", "seq=9"),
                         outgoing.replace("seq=10", "seq=9")),
                        (post.replace("completed=45045", "completed=45026"), incoming, outgoing)):
            with self.subTest(invalid=invalid):
                self.assertFalse(self.report(invalid, (confirmed, *planes),
                                             require_external_pair=True)["frame_chain"]["complete"])
        for wrong_sidecar in ((confirmed,), (confirmed, confirmed, *planes),
                              (confirmed, *(r.replace("8722", "84") for r in planes)),
                              (confirmed.replace("confirmed-present=8722", "confirmed-present=84"), *planes)):
            self.assertFalse(self.report((post, incoming, outgoing), wrong_sidecar,
                                         require_external_pair=True)["frame_chain"]["complete"])
        # A valid legacy name or the generic native preview must not rescue a
        # missing bitmap with the interval explicitly required by schema 2.
        (self.root / "pass_f0084_s10_fsr_out.bmp").write_bytes(data)
        (self.root / "pass_f0084_p8722_s10_fsr_out.bmp").unlink()
        self.assertFalse(self.report((post, incoming, outgoing), (confirmed, *planes),
                                     require_external_pair=True)["frame_chain"]["complete"])


if __name__ == "__main__":
    unittest.main()
