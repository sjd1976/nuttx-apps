/* The GPS core's DSP firmware (32,764 bytes, Garmin's).  NOT part of this
 * repository: tools/extract_blobs.py --device 52 extracts it from the official
 * firmware into blobs/nuvi52/gps_dsp.bin.
 */
        .section .rodata
        .balign 4
        .global g_gps_dsp
        .global g_gps_dsp_end
g_gps_dsp:
        .incbin "gps_dsp.bin"
g_gps_dsp_end:
