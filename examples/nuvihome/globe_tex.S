/* 512x256 RGB565 equirectangular Earth map (NASA Blue Marble "Land Ocean
 * Ice", public domain; via Wikimedia Commons Land_ocean_ice_2048.jpg,
 * downscaled).  Longitude -180 at column 0, north at row 0.
 */
        .section .rodata
        .balign 4
        .global g_earth_tex
g_earth_tex:
        .incbin "earth512.rgb565"
