import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from tools.ffmpeg_patch_utils import CustomPatchTargetError, normalize_custom_patch_targets


PROJECT_ROOT = Path(__file__).resolve().parents[2]
PATCH_DIR = PROJECT_ROOT / "tools" / "patches" / "ffmpeg"
PINNED_FFMPEG = PROJECT_ROOT / "ffmpeg_build" / "repos" / "ffmpeg"


def added_patch_lines(patch_text: str) -> str:
    return "\n".join(
        line[1:]
        for line in patch_text.splitlines()
        if line.startswith("+") and not line.startswith("+++")
    )


class FfmpegCustomPatchTest(unittest.TestCase):
    def test_project_patches_apply_strictly_to_pinned_ffmpeg(self) -> None:
        git = shutil.which("git")
        if git is None:
            self.fail("git is required to validate the project FFmpeg patches")

        patches = [
            PATCH_DIR / "0001-matroska-add-timestamp-precision-option.patch",
            PATCH_DIR / "0002-nvenc-bframe-cfr-improvements.patch",
            PATCH_DIR / "0003-rtmps-forward-tcp-nodelay.patch",
            PATCH_DIR / "0004-schannel-guard-disabled-dtls-helpers.patch",
            PATCH_DIR / "0005-nvenc-idr-free-dynamic-bitrate.patch",
            PATCH_DIR / "0006-amfenc-av1-hdr-mastering-units.patch",
            PATCH_DIR / "0007-aac-nmr-bounded-frame-legality.patch",
            PATCH_DIR / "0009-nvenc-chroma-sample-location.patch",
            PATCH_DIR / "0010-nvenc-qp-delta-map.patch",
            PATCH_DIR / "0011-nvenc-wrapper-picture-order.patch",
            PATCH_DIR / "0012-vulkan-headers-1.4.370.patch",
            PATCH_DIR / "0013-nvenc-rate-control-reset.patch",
        ]
        targets = [
            Path("libavcodec/amfenc.c"),
            Path("libavcodec/aacenc.c"),
            Path("libavcodec/aacenc.h"),
            Path("libavcodec/aaccoder_nmr.h"),
            Path("libavformat/matroskaenc.c"),
            Path("libavformat/rtmpproto.c"),
            Path("libavformat/tls_schannel.c"),
            Path("libavcodec/nvenc.c"),
            Path("libavcodec/nvenc.h"),
            Path("libavcodec/nvenc_av1.c"),
            Path("libavcodec/nvenc_h264.c"),
            Path("libavcodec/nvenc_hevc.c"),
            Path("libavutil/hwcontext_vulkan.c"),
        ]

        # Only a host that builds FFmpeg from source has the pinned checkout;
        # Linux consumes prebuilt MSYS2 FFmpeg packages and never creates it.
        # Skip loudly in that case rather than failing on a missing input, but
        # still fail when the checkout exists and is incomplete, because that is
        # a broken pin rather than an absent one.
        if not PINNED_FFMPEG.is_dir():
            self.skipTest(
                f"pinned FFmpeg checkout is absent at {PINNED_FFMPEG}; "
                "run a source FFmpeg build (python build.py) to validate the project patches"
            )
        missing = [str(relative) for relative in targets if not (PINNED_FFMPEG / relative).is_file()]
        if missing:
            self.fail(f"pinned FFmpeg checkout at {PINNED_FFMPEG} is missing patch targets: {', '.join(missing)}")

        with tempfile.TemporaryDirectory() as temp_dir:
            root = Path(temp_dir) / "ffmpeg"
            root.mkdir()
            subprocess.run([git, "init", "--quiet"], cwd=root, check=True)
            for relative in targets:
                destination = root / relative
                destination.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(PINNED_FFMPEG / relative, destination)

            normalize_custom_patch_targets(str(root), [str(patch) for patch in patches])
            # In order, one at a time, as build_ffmpeg.py applies them: 0002 and
            # 0005 both change nvenc.c, and one combined --check would test 0005
            # against the unpatched file.
            for patch in patches:
                subprocess.run([git, "apply", "--check", "--verbose", str(patch)], cwd=root, check=True)
                subprocess.run([git, "apply", str(patch)], cwd=root, check=True)

            amfenc = (root / "libavcodec/amfenc.c").read_text(encoding="utf-8")
            nvenc = (root / "libavcodec/nvenc.c").read_text(encoding="utf-8")
            matroska = (root / "libavformat/matroskaenc.c").read_text(encoding="utf-8")
            rtmp = (root / "libavformat/rtmpproto.c").read_text(encoding="utf-8")
            self.assertIn(
                "amf_av1_hdr_mastering_units(frame, hdrmeta);\n"
                "                    AMF_ASSIGN_PROPERTY_INTERFACE(res, ctx->encoder, "
                "AMF_VIDEO_ENCODER_AV1_INPUT_HDR_METADATA",
                amfenc,
            )
            self.assertEqual(amfenc.count("amf_av1_hdr_mastering_units(frame, hdrmeta);"), 1)
            self.assertIn("Automatic B-reference mode", nvenc)
            self.assertIn("params.forceIDR = !ctx->idr_free_bitrate_change && !ctx->own_order;", nvenc)
            self.assertIn("max_qp_b is ignored in constant-QP mode", nvenc)
            self.assertIn("vui->chromaSampleLocationFlag = 1;", nvenc)
            self.assertIn("av1->chromaSamplePosition = 1;", nvenc)
            self.assertIn("av1->chromaSamplePosition = 2;", nvenc)
            self.assertIn("rcParams.qpMapMode = NV_ENC_QP_MAP_DELTA;", nvenc)
            self.assertIn("timestamp_precision", matroska)
            self.assertIn('"?tcp_nodelay=%d", rt->tcp_nodelay', rtmp)

    def test_matroska_patch_preserves_exact_timebase_and_block_range(self) -> None:
        patch_text = (PATCH_DIR / "0001-matroska-add-timestamp-precision-option.patch").read_text(
            encoding="utf-8"
        )
        added = added_patch_lines(patch_text)

        self.assertIn("duration_den = (int64_t)duration.den * timestamp_precision", added)
        self.assertIn("av_rescale(s->duration, 1000, mkv->timestamp_precision)", added)
        self.assertIn(
            "avpriv_set_pts_info(st, 64, (unsigned)mkv->timestamp_precision, 1000000000)",
            added,
        )
        self.assertIn("cluster_time < INT16_MIN", added)
        self.assertIn("INT16_MAX", added)
        self.assertNotIn("1000000000LL / mkv->timestamp_precision", added)

    def test_nvenc_patch_keeps_explicit_policy_distinct_from_preset_defaults(self) -> None:
        patch_text = (PATCH_DIR / "0002-nvenc-bframe-cfr-improvements.patch").read_text(
            encoding="utf-8"
        )
        added = added_patch_lines(patch_text)

        self.assertIn("if (ctx->aq >= 0)", added)
        self.assertIn("if (ctx->temporal_aq >= 0)", added)
        self.assertIn("if (ctx->rc_lookahead == 0)", added)
        self.assertIn("NV_ENC_CAPS_SUPPORT_BFRAME_REF_MODE", added)
        self.assertIn("max_qp_b", added)
        self.assertIn("NV_ENC_PIC_TYPE_INTRA_REFRESH", added)
        self.assertIn("NV_ENC_PIC_TYPE_SWITCH", added)
        self.assertNotIn("Reduced lookahead safety margin", added)
        self.assertNotIn("ff_nvenc_receive_packet", added)
        self.assertNotIn("capability not reported for AV1, attempting anyway", added)
        self.assertNotIn("treating as P-frame", added)

    def test_nvenc_bitrate_patch_is_opt_in_and_reports_its_outcome(self) -> None:
        patch_text = (PATCH_DIR / "0005-nvenc-idr-free-dynamic-bitrate.patch").read_text(encoding="utf-8")
        added = added_patch_lines(patch_text)
        # Upstream keeps resetting with an IDR unless a caller opts in, and only
        # GPUs with dynamic bitrate support take the IDR-free path.
        self.assertIn('"idr_free_bitrate_change"', added)
        self.assertIn("{ .i64 = 0 }, 0, 1, VE }", added)
        self.assertIn("params.resetEncoder = !ctx->idr_free_bitrate_change;", added)
        self.assertIn("ctx->dyn_bitrate_supported = ctx->support_dyn_bitrate > 0;", added)
        self.assertIn("ctx->bitrate_reconfig_failures++;", added)
        self.assertIn("ctx->bitrate_reconfigs++;", added)
        self.assertIn("AV_OPT_FLAG_READONLY", added)
        self.assertNotIn("params.resetEncoder = 0;", added)

    def test_nvenc_rate_control_reset_is_on_request_and_belongs_to_a_key_frame(self) -> None:
        patch_text = (PATCH_DIR / "0013-nvenc-rate-control-reset.patch").read_text(encoding="utf-8")
        added = added_patch_lines(patch_text)
        self.assertEqual(added.count("OFFSET(reset_rate_control), AV_OPT_TYPE_BOOL, { .i64 = 0 }, 0, 1, VE }"), 3)
        self.assertEqual(added.count("OFFSET(rate_control_reset_failures), AV_OPT_TYPE_INT"), 3)
        # In a group the wrapper orders only its key frame may start anew.
        self.assertIn("if (ctx->reset_rate_control && pic_params->pictureType == NV_ENC_PIC_TYPE_IDR)", added)
        self.assertIn("if (ctx->reset_rate_control && !ctx->own_order)", added)
        # One request, one reset, also when NVENC refuses it.
        self.assertIn("ctx->reset_rate_control = 0;", added)

    def test_amf_av1_patch_writes_mastering_metadata_in_av1_units(self) -> None:
        patch_text = (PATCH_DIR / "0006-amfenc-av1-hdr-mastering-units.patch").read_text(encoding="utf-8")
        added = added_patch_lines(patch_text)
        removed = [line for line in patch_text.splitlines() if line.startswith("-") and not line.startswith("---")]
        # AV1 spec 6.7.4: 0.16 chromaticities, 24.8 luminance_max, 18.14
        # luminance_min - the denominators nvenc and qsvenc already use for AV1.
        self.assertIn("av_rescale(value.num, 1 << 16, value.den)", added)
        self.assertIn("av_rescale(mdm->max_luminance.num, 1 << 8, mdm->max_luminance.den)", added)
        self.assertIn("av_rescale(mdm->min_luminance.num, 1 << 14, mdm->min_luminance.den)", added)
        for field in ("redPrimary", "greenPrimary", "bluePrimary", "whitePoint"):
            self.assertIn(f"hdrmeta->{field}[0]", added)
            self.assertIn(f"hdrmeta->{field}[1]", added)
        # Only the AV1 branch converts; H.264/HEVC keep the shared SEI-unit
        # helper, and content light levels stay plain cd/m2.
        self.assertEqual(added.count("amf_av1_hdr_mastering_units(frame, hdrmeta);"), 1)
        self.assertNotIn("ContentLightLevel", added)
        self.assertNotIn("FrameAverageLightLevel", added)
        self.assertEqual(removed, [])

    def test_nvenc_chroma_location_patch_maps_420_siting_across_all_three_codecs(self) -> None:
        patch_text = (PATCH_DIR / "0009-nvenc-chroma-sample-location.patch").read_text(encoding="utf-8")
        added = added_patch_lines(patch_text)
        removed = [line for line in patch_text.splitlines() if line.startswith("-") and not line.startswith("---")]

        self.assertEqual(added.count("vui->chromaSampleLocationFlag = 1;"), 2)
        self.assertEqual(added.count("avctx->chroma_sample_location - 1;"), 4)
        self.assertIn("h264->chromaFormatIDC == 1", added)
        self.assertIn("hevc->chromaFormatIDC == 1", added)
        self.assertIn("av1->chromaFormatIDC == 1", added)
        self.assertIn("av1->chromaSamplePosition = 1;", added)
        self.assertIn("av1->chromaSamplePosition = 2;", added)
        self.assertEqual(removed, [])

    def test_nvenc_qp_map_patch_is_opt_in_and_rejects_foreign_buffers(self) -> None:
        patch_text = (PATCH_DIR / "0010-nvenc-qp-delta-map.patch").read_text(encoding="utf-8")
        added = added_patch_lines(patch_text)
        removed = [line for line in patch_text.splitlines() if line.startswith("-") and not line.startswith("---")]
        # Without the option NVENC keeps ignoring maps, and opaque_ref belongs to
        # the caller: only a buffer with exactly one byte per block is a map.
        self.assertEqual(added.count("OFFSET(qp_delta_map), AV_OPT_TYPE_BOOL,  { .i64 = 0 }, 0, 1, VE }"), 3)
        self.assertEqual(added.count("OFFSET(qp_delta_map_frames), AV_OPT_TYPE_INT"), 3)
        self.assertIn("if (ctx->qp_delta_map)", added)
        self.assertIn("!ctx->qp_delta_map || !frame->opaque_ref || frame->opaque_ref->size != blocks", added)
        self.assertEqual(removed, [])

    def test_nvenc_picture_order_patch_is_opt_in_for_all_three_codecs(self) -> None:
        patch_text = (PATCH_DIR / "0011-nvenc-wrapper-picture-order.patch").read_text(encoding="utf-8")
        added = added_patch_lines(patch_text)
        # Without the option NVENC keeps deciding the picture types.
        self.assertEqual(added.count("OFFSET(picture_order), AV_OPT_TYPE_BOOL, { .i64 = 0 }, 0, 1, VE }"), 3)
        self.assertEqual(added.count("OFFSET(own_order), AV_OPT_TYPE_INT"), 3)
        self.assertIn("if (!ctx->picture_order)", added)
        self.assertIn("ctx->init_encode_params.enablePTD = !ctx->own_order;", added)

    def test_rtmps_patch_forwards_low_latency_socket_policy(self) -> None:
        patch_text = (PATCH_DIR / "0003-rtmps-forward-tcp-nodelay.patch").read_text(
            encoding="utf-8"
        )
        added = added_patch_lines(patch_text)

        self.assertIn('"?tcp_nodelay=%d", rt->tcp_nodelay', added)

    def test_schannel_patch_keeps_stream_tls_linkable_without_udp_protocol(self) -> None:
        patch_text = (PATCH_DIR / "0004-schannel-guard-disabled-dtls-helpers.patch").read_text(
            encoding="utf-8"
        )
        added = added_patch_lines(patch_text)

        self.assertIn("#if CONFIG_DTLS_PROTOCOL", added)
        self.assertIn("ff_udp_get_last_recv_addr", patch_text)
        self.assertIn("ff_udp_set_remote_addr", patch_text)

    def test_crlf_target_is_normalized_before_strict_git_apply(self) -> None:
        git = shutil.which("git")
        if git is None:
            self.fail("git is required to validate strict custom patch application")

        with tempfile.TemporaryDirectory() as temp_dir:
            root = Path(temp_dir)
            # build.py routes TEMP into the workspace, so make this fixture its
            # own repository instead of letting Git discover the parent checkout.
            subprocess.run([git, "init", "--quiet"], cwd=root, check=True)
            target = root / "libavformat" / "sample.c"
            target.parent.mkdir()
            target.write_bytes(b"first\r\nold value\r\nlast\r\n")
            patch = root / "change.patch"
            patch.write_bytes(
                b"diff --git a/libavformat/sample.c b/libavformat/sample.c\n"
                b"--- a/libavformat/sample.c\n"
                b"+++ b/libavformat/sample.c\n"
                b"@@ -1,3 +1,3 @@\n"
                b" first\n"
                b"-old value\n"
                b"+new value\n"
                b" last\n"
            )

            self.assertEqual(
                normalize_custom_patch_targets(str(root), [str(patch)]),
                ["libavformat/sample.c"],
            )
            self.assertEqual(target.read_bytes(), b"first\nold value\nlast\n")
            subprocess.run([git, "apply", "--check", str(patch)], cwd=root, check=True)
            subprocess.run([git, "apply", str(patch)], cwd=root, check=True)
            self.assertIn(
                target.read_bytes(),
                (b"first\nnew value\nlast\n", b"first\r\nnew value\r\nlast\r\n"),
            )

    def test_target_traversal_is_rejected_before_any_file_is_changed(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = Path(temp_dir) / "working"
            root.mkdir()
            outside = Path(temp_dir) / "outside.c"
            outside.write_bytes(b"old\r\n")
            patch = Path(temp_dir) / "escape.patch"
            patch.write_bytes(
                b"diff --git a/../outside.c b/../outside.c\n"
                b"--- a/../outside.c\n"
                b"+++ b/../outside.c\n"
                b"@@ -1 +1 @@\n-old\n+new\n"
            )

            with self.assertRaises(CustomPatchTargetError):
                normalize_custom_patch_targets(str(root), [str(patch)])
            self.assertEqual(outside.read_bytes(), b"old\r\n")

    def test_duplicate_targets_are_normalized_once(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = Path(temp_dir)
            target = root / "source.c"
            target.write_bytes(b"line\r\n")
            patches = []
            for index in range(2):
                patch = root / f"change-{index}.patch"
                patch.write_bytes(
                    b"diff --git a/source.c b/source.c\n"
                    b"--- a/source.c\n"
                    b"+++ b/source.c\n"
                    b"@@ -1 +1 @@\n-line\n+changed\n"
                )
                patches.append(str(patch))

            self.assertEqual(normalize_custom_patch_targets(str(root), patches), ["source.c"])
            self.assertEqual(target.read_bytes(), b"line\n")

    def test_deleted_crlf_target_is_normalized_from_old_path_header(self) -> None:
        with tempfile.TemporaryDirectory() as temp_dir:
            root = Path(temp_dir)
            target = root / "deleted.c"
            target.write_bytes(b"old\r\n")
            patch = root / "delete.patch"
            patch.write_bytes(
                b"diff --git a/deleted.c b/deleted.c\n"
                b"deleted file mode 100644\n"
                b"--- a/deleted.c\n"
                b"+++ /dev/null\n"
                b"@@ -1 +0,0 @@\n"
                b"-old\n"
            )

            self.assertEqual(normalize_custom_patch_targets(str(root), [str(patch)]), ["deleted.c"])
            self.assertEqual(target.read_bytes(), b"old\n")


if __name__ == "__main__":
    unittest.main()
