include $(APPDIR)/Make.defs

PROGNAME  = $(CONFIG_EXAMPLES_NUVIGPS_PROGNAME)
PRIORITY  = $(CONFIG_EXAMPLES_NUVIGPS_PRIORITY)
STACKSIZE = $(CONFIG_EXAMPLES_NUVIGPS_STACKSIZE)
MODULE    = $(CONFIG_EXAMPLES_NUVIGPS)

MAINSRC = gps_main.c
CSRCS   = gps_nav.c
ifeq ($(CONFIG_STA206X_GPS),y)
CSRCS  += gps_sta.c              # nuvi 1390: on-chip coprocessor via /dev/gps
CSRCS  += gps_sta_meas.c         # nuvi 1390: 0x1b blocks -> transmit times -> fix
CSRCS  += gps_state.c            # nuvi 1390: warm-start state on the GARMIN drive
else ifeq ($(CONFIG_OMAP16XX_GPS),y)
CSRCS  += gps_serial.c           # receivers that compute the fix themselves
ifeq ($(CONFIG_ARCH_BOARD_NUVI200),y)
CSRCS  += gps_garmin.c           # nuvi 200: ST receiver, Garmin packets
else
CSRCS  += gps_sirf.c             # nuvi 350: SiRF receiver
endif
else
CSRCS  += gps_proto.c
ASRCS   = gps_dsp.S
endif

# DSP image (Garmin firmware, not in git):
#   python3 tools/extract_blobs.py --device 52
# Writes blobs/nuvi52/gps_dsp.bin (also searched in this directory).

NUVI52_BLOB_DIR ?= $(APPDIR)/../blobs/nuvi52
AFLAGS += -I$(CURDIR) -I$(NUVI52_BLOB_DIR)

include $(APPDIR)/Application.mk
