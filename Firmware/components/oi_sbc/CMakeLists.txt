# SBC decoder of Bluedroid (Open Interface, Apache-2.0), compiled from the ESP-IDF tree.
# With CONFIG_BT_A2DP_USE_EXTERNAL_CODEC the stack leaves it out (SBC_DEC_INCLUDED is only set for the internal
# codec path), and the C build of esp_audio_codec's SBC decoder for the S31 is slow (about 70 % of core 0 at
# 48 kHz, bitpool 58; its assembly build uses the PIE, which only core 1 has: FreeRTOS moves the task there).
# The stub common/bt_target.h replaces the stack's configuration header: only SBC_DEC_INCLUDED is needed.
set(dir "$ENV{IDF_PATH}/components/bt/host/bluedroid/external/sbc/decoder")
idf_component_register(
    SRCS
        "${dir}/srce/alloc.c"
        "${dir}/srce/bitalloc-sbc.c"
        "${dir}/srce/bitalloc.c"
        "${dir}/srce/bitstream-decode.c"
        "${dir}/srce/decoder-oina.c"
        "${dir}/srce/decoder-private.c"
        "${dir}/srce/decoder-sbc.c"
        "${dir}/srce/dequant.c"
        "${dir}/srce/framing-sbc.c"
        "${dir}/srce/framing.c"
        "${dir}/srce/oi_codec_version.c"
        "${dir}/srce/synthesis-8-generated.c"
        "${dir}/srce/synthesis-dct8.c"
        "${dir}/srce/synthesis-sbc.c"
    INCLUDE_DIRS "${dir}/include"
    PRIV_INCLUDE_DIRS "stub")
# Third-party code: its own warnings are not ours to fix
target_compile_options(${COMPONENT_LIB} PRIVATE -w)
