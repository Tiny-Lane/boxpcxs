RFC 6716 Opus Reference Decoder (BSD-3-Clause License, see LICENSE.txt)

Vendored single-translation-unit amalgamation for boxpcxs audio_backend:
- opus_rfc6716_vendor.cpp: Embedded RFC 6716 CELT + SILK + Hybrid reference
  decoder wrapped in pc_compat::audio::detail::opus_rfc6716, plus the thin
  pc_compat::audio::detail::OpusStream* adapter declared in
  audio_backend/src/codec_internal.h.
