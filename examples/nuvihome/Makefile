include $(APPDIR)/Make.defs

PROGNAME  = $(CONFIG_EXAMPLES_NUVIHOME_PROGNAME)
PRIORITY  = $(CONFIG_EXAMPLES_NUVIHOME_PRIORITY)
STACKSIZE = $(CONFIG_EXAMPLES_NUVIHOME_STACKSIZE)
MODULE    = $(CONFIG_EXAMPLES_NUVIHOME)

MAINSRC = nuvihome_main.c
CSRCS   = powertest.c rundown.c tides.c
CSRCS  += ui.c settings.c sound.c files.c paint.c touch.c wavplay.c sysinfo.c
CSRCS  += update.c settings_ui.c gps_screen.c widgets.c power.c home.c apps.c
CSRCS  += diag.c
ifneq ($(CONFIG_ARCH_CHIP_OMAP16XX),y)
CSRCS  += fwu.c usbdrive.c
endif
ifeq ($(CONFIG_OMAP16XX_FWUPDATE),y)
CSRCS  += fwu200.c
endif
ifneq ($(CONFIG_EXAMPLES_NUVIGPS),)
CSRCS  += globe.c
ASRCS   = globe_tex.S
endif
CFLAGS += -I$(APPDIR)/examples/nuvigps
ifneq ($(CONFIG_EXAMPLES_NUVIBT),)
CSRCS  += phone.c solar.c
CFLAGS += -I$(APPDIR)/examples/nuvibt
endif
ifneq ($(CONFIG_NET_SLIP),)
CSRCS  += netapp.c weather.c wx_common.c webcams.c
endif
ifneq ($(CONFIG_AUDIOUTILS_LIBMAD),)
CSRCS  += mp3play.c music.c
CFLAGS += -I$(APPDIR)/audioutils/libmad/libmad
endif
ifneq ($(CONFIG_ELF)$(CONFIG_LIBC_DLFCN),)
CSRCS  += myapps.c
endif

include $(APPDIR)/Application.mk
