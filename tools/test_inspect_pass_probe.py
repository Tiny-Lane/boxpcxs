"""Offline fixtures for the recorder's existing sidecars and BMP wire format."""

from pathlib import Path
import struct
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

from inspect_pass_probe import TAGS, inspect, main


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


READBACK_V2 = "present-readback-schema=2"


def v2_plane(row, plane):
    token = 17441 if plane == 0 else 0
    return f"{row} {READBACK_V2} scene=84 queue=0xB1 scene-token={token}"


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

    def test_compute_requires_complete_native_raw_slice(self):
        phase = "translated-compute-post"
        meta = META.replace("seq=0", "seq=14 schema=2 scene=84").replace("command-list-close", phase)
        target = (f"seq=14 schema=2 scene=84 present=8722 phase={phase} tag=uav_volume size=1x1 saved=1 "
                  "source-resource=0xD1 subresource=0 binding-token=11 write-epoch=12 shader=0x42 "
                  "source-depth=3 source-z=2 pixel-bytes=4 raw-saved=1 raw-bytes=4")
        path = self.root / "pass_f0084_p8722_s14_uav_volume.bmp"
        path.write_bytes((self.root / "pass_f0084_s00_gb_rt0.bmp").read_bytes())
        raw = path.with_suffix(".raw")
        raw.write_bytes(bytes(4))
        probe, = self.report(probes=(meta, target))["probes"]
        self.assertTrue(probe["present_matched"], probe)
        self.assertEqual(probe["targets"][0]["raw-file"], raw.name)
        invalid = target.replace("source-z=2", "source-z=3")
        probe, = self.report(probes=(meta, invalid))["probes"]
        self.assertFalse(probe["present_matched"], probe)
        raw.write_bytes(bytes(3))
        probe, = self.report(probes=(meta, target))["probes"]
        self.assertFalse(probe["present_matched"], probe)

    def test_exposure_requires_exact_writer_and_single_texel(self):
        phase = "exposure-draw-post"
        meta = META.replace("seq=0", "seq=16 schema=2 scene=84").replace("command-list-close", phase)
        target = (f"seq=16 schema=2 scene=84 present=8722 phase={phase} tag=exposure_rt size=1x1 saved=1 "
                  "source-resource=0xD1 subresource=0 viewFmt=2 source-depth=1 source-z=0 pixel-bytes=16 "
                  "shader=0xefcdab8967452301 writer-op=41 writer-pso=0x12 raw-saved=1 raw-bytes=16 "
                  "shader-sha=0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef")
        path = self.root / "pass_f0084_p8722_s16_exposure_rt.bmp"
        path.write_bytes((self.root / "pass_f0084_s00_gb_rt0.bmp").read_bytes())
        path.with_suffix(".raw").write_bytes(bytes(16))
        probe, = self.report(probes=(meta, target))["probes"]
        self.assertTrue(probe["present_matched"], probe)
        for valid, invalid in (("efcdab8967452301", "ff"), ("writer-op=41", "writer-op=4294967295"),
                               ("shader-sha=0123", "shader-sha=xxxx"),
                               ("writer-pso=0x12", "writer-pso=0x0"), ("source-depth=1", "source-depth=2"),
                               ("viewFmt=2", "viewFmt=10"), ("pixel-bytes=16", "pixel-bytes=8")):
            with self.subTest(invalid=invalid):
                probe, = self.report(probes=(meta, target.replace(valid, invalid)))["probes"]
                self.assertFalse(probe["present_matched"], probe)

    def graphics_pair(self, seq):
        phase = "selected-graphics-draw"
        meta = META.replace("seq=0", f"seq={seq} schema=2 scene=84").replace("command-list-close", phase)
        target = (f"seq={seq} schema=2 scene=84 present=8722 phase={phase} size=2x1 saved=1 draws=1 rts=1 "
                  "source-resource=0xD1 subresource=1 binding-token=0 resFmt=9 fpFmt=9 viewFmt=10 "
                  "source-depth=1 source-z=0 pixel-bytes=8 raw-saved=1 raw-bytes=16 "
                  "writer-op=0 writer-pso=0x12 shader=0xefcdab8967452301 shader-sha=" + "0123456789abcdef" * 4)
        preview = bytearray(54 + 8)
        struct.pack_into("<2sIIIIiiHHI", preview, 0, b"BM", len(preview), 0, 54, 40, 2, -1, 1, 24, 0)
        for tag in ("draw_rt_before", "draw_rt_after"):
            path = self.root / f"pass_f0084_p8722_s{seq:02}_{tag}.bmp"
            path.write_bytes(preview)
            path.with_suffix(".raw").write_bytes(bytes(16))
        return meta, target + " tag=draw_rt_before", target + " tag=draw_rt_after"

    def test_selected_draw_slots_require_one_complete_pair_per_lease(self):
        meta, before, after = self.graphics_pair(18)
        second = self.graphics_pair(19)
        probes = self.report((after, *second, meta, before))["probes"]
        self.assertEqual([p["seq"] for p in probes], [18, 19])
        for p in probes:
            self.assertTrue(p["present_matched"], p)
            self.assertEqual({t["raw-file"] for t in p["targets"]},
                             {f"pass_f0084_p8722_s{p['seq']}_draw_rt_{side}.raw" for side in ("before", "after")})
        for rows in ((meta, before), (meta, after), (meta, before, before, after),
                     (meta, before, second[0], second[2]), self.graphics_pair(17), self.graphics_pair(20)):
            with self.subTest(rows=rows):
                self.assertFalse(any(p["present_matched"] for p in self.report(rows)["probes"]))
        (self.root / "pass_f0084_p8722_s18_draw_rt_after.raw").write_bytes(bytes(15))
        self.assertFalse(self.report((meta, before, after))["probes"][0]["present_matched"])

    def test_selected_draw_rejects_mixed_writers_and_targets(self):
        meta, before, after = self.graphics_pair(18)
        for source, replacement in (("0xD1", "0xD2"), ("subresource=1", "subresource=2"),
                                    ("binding-token=0", "binding-token=1"), ("viewFmt=10", "viewFmt=9"),
                                    ("writer-op=0", "writer-op=1"), ("writer-pso=0x12", "writer-pso=0x34"),
                                    ("abcdef tag=", "abcdee tag="), ("source-depth=1", "source-depth=2"),
                                    ("draws=1", "draws=0"), ("raw-saved=1", "raw-saved=0")):
            with self.subTest(replacement=replacement):
                p, = self.report((meta, before, after.replace(source, replacement)))["probes"]
                self.assertFalse(p["present_matched"], p)

    def test_require_graphics_pair_does_not_accept_unrelated_reads(self):
        with patch("sys.argv", ["inspect_pass_probe", str(self.root), "--frame", "84",
                                "--require-graphics-pair"]), patch("builtins.print"):
            self.report()
            self.assertEqual(main(), 1)
            self.report(self.graphics_pair(19))
            self.assertEqual(main(), 0)

    def test_required_draw_must_follow_the_scene_token_in_a_frame_chain(self):
        external, planes = self.interval_external_sidecars()
        confirmed = PRESENT.replace("tokens=0/", "tokens=19312/") + " " + READBACK_V2
        side = (confirmed, v2_plane(planes[0], 0), v2_plane(planes[1], 2))
        meta, before, after = self.graphics_pair(18)
        with patch("sys.argv", ["inspect_pass_probe", str(self.root), "--frame", "84",
                                "--require-graphics-pair", "--require-external-pair"]), patch("builtins.print"):
            self.report((*external, meta, before, after), side)
            self.assertEqual(main(), 0)
            self.report((*external, meta.replace("token=17441", "token=19312"), before, after), side)
            self.assertEqual(main(), 1)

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
        self.assertEqual(chain["scene_token_source"], "legacy-input0-assumption")

        # A full chain must also prove current P1 provenance, unlike external-only mode.
        v2_side = (PRESENT.replace("tokens=0/17441", "tokens=19312/17441") + " " + READBACK_V2,
                   RECORD, SUBMIT, *(v2_plane(p, i) for i, p in enumerate(planes)))
        v2_chain = self.report(base, v2_side, True)["frame_chain"]
        self.assertTrue(v2_chain["complete"], v2_chain)
        self.assertEqual((v2_chain["scene_token"], v2_chain["scene_token_source"]), (17441, "presenter-p0"))
        wrong_p1 = (*v2_side[:4], v2_side[4].replace("0xB1", "0xB2"), v2_side[5])
        self.assertFalse(self.report(base, wrong_p1, True)["frame_chain"]["complete"])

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


    def interval_external_sidecars(self):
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
        return (post, outgoing, incoming), planes

    def test_interval_tagged_external_pair_needs_no_gbuffer_and_does_not_join_preview_ordinal(self):
        (post, outgoing, incoming), planes = self.interval_external_sidecars()
        confirmed = PRESENT.replace("tokens=0/17441", "tokens=17441/0")
        report = self.report((post, outgoing, incoming), (confirmed, *planes), require_external_pair=True)
        self.assertEqual(report["scene_3d_ordinal"], 84)
        self.assertEqual(report["frame_chain"]["presentx_interval"], 8722)
        self.assertTrue(report["frame_chain"]["complete"], report)
        self.assertEqual(report["frame_chain"]["external_seqs"], [10])
        self.assertEqual(report["frame_chain"]["planes"], [0, 2])
        self.assertEqual(report["frame_chain"]["scene_token_source"], "legacy-input0-assumption")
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
        exact_output = self.root / "pass_f0084_p8722_s10_fsr_out.bmp"
        (self.root / "pass_f0084_s10_fsr_out.bmp").write_bytes(exact_output.read_bytes())
        exact_output.unlink()
        self.assertFalse(self.report((post, incoming, outgoing), (confirmed, *planes),
                                     require_external_pair=True)["frame_chain"]["complete"])

    def test_present_p0_v2_requires_matching_queue_scene_interval_and_unique_schema(self):
        probes, planes = self.interval_external_sidecars()
        old = PRESENT.replace("tokens=0/17441", "tokens=19312/17441")
        confirm = f"{old} {READBACK_V2}"
        p0, p2 = (v2_plane(plane, index) for index, plane in zip((0, 2), planes))

        def chain(confirmation=confirm, first=p0, output=p2, *, probe_rows=probes):
            return self.report(probe_rows, (confirmation, first, output), require_external_pair=True)["frame_chain"]

        result = chain()
        self.assertTrue(result["complete"], result)
        self.assertEqual((result["scene_token"], result["scene_token_source"]), (17441, "presenter-p0"))
        a_only = tuple(r.replace("token=17441", "token=19312") for r in probes)
        self.assertFalse(chain(probe_rows=a_only)["complete"])
        self.assertFalse(chain(confirmation=old, first=planes[0], output=planes[1])["complete"])
        self.assertTrue(self.report(probes, (old, *planes))["probes"][0]["present_matched"])

        for name, values in {
            "p0 queue mismatch": {"first": p0.replace("0xB1", "0xB2")},
            "p2 queue mismatch": {"output": p2.replace("0xB1", "0xB2")},
            "p0 different scene": {"first": p0.replace("scene=84", "scene=85")},
            "p0 different interval": {"first": p0.replace("present=8722", "present=8723")},
            "p0 nonmember token": {"first": p0.replace("scene-token=17441", "scene-token=17442")},
            "p0 zero token": {"first": p0.replace("scene-token=17441", "scene-token=0")},
            "p0 noncanonical token": {"first": p0.replace("scene-token=17441", "scene-token=17_441")},
            "p0 duplicate token": {"first": f"{p0.replace('scene-token=17441', 'scene-token=19312')} scene-token=17441"},
            "p0 unassignable interval": {"first": p0.replace("present=8722", "present=?")},
            "old p0 plus new p2": {"first": planes[0]},
            "old all planes plus new confirmation": {"first": planes[0], "output": planes[1]},
            "bare p0 schema marker": {"first": p0.replace(READBACK_V2, "present-readback-schema")},
            "unsupported p0 schema": {"first": p0.replace(READBACK_V2, "present-readback-schema=3")},
            "old confirmation plus new planes": {"confirmation": old},
            "duplicate confirmation queue": {"confirmation": f"{confirm.replace('queue=00B1', 'queue=00B2')} queue=00B1"},
            "nonzero successful status": {"confirmation": confirm.replace("hr=0x00000000", "hr=0x087A0001")},
        }.items():
            with self.subTest(name=name):
                self.assertFalse(chain(**values)["complete"])
        self.assertFalse(self.report(probes, (confirm, p0, p0, p2), require_external_pair=True)
                         ["frame_chain"]["complete"])


if __name__ == "__main__":
    unittest.main()
