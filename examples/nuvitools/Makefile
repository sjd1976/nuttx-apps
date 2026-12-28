include $(APPDIR)/Make.defs

ifeq ($(CONFIG_ARCH_CHIP_OMAP16XX),y)
PROGNAME  = snap tscal recv gpsraw
else ifeq ($(CONFIG_ARCH_CHIP_MT3351),y)
PROGNAME  = prof snap
else
PROGNAME  = snap
endif
PRIORITY  = 110 110 110 110 110
STACKSIZE = 4096 4096 4096 4096 4096
MODULE    = $(CONFIG_EXAMPLES_NUVITOOLS)

ifeq ($(CONFIG_ARCH_CHIP_OMAP16XX),y)
MAINSRC = snap_main.c tscal_main.c recv_main.c gpsraw_main.c
else ifeq ($(CONFIG_ARCH_CHIP_MT3351),y)
MAINSRC = prof_main.c snap_main.c
else
MAINSRC = snap_main.c
endif

ifeq ($(CONFIG_ARCH_BOARD_NUVI200),y)
PROGNAME += chgtest
MAINSRC  += chgtest_main.c
endif

include $(APPDIR)/Application.mk
