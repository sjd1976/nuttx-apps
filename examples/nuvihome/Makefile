include $(APPDIR)/Make.defs

PROGNAME  = $(CONFIG_EXAMPLES_NUVIHOME_PROGNAME)
PRIORITY  = $(CONFIG_EXAMPLES_NUVIHOME_PRIORITY)
STACKSIZE = $(CONFIG_EXAMPLES_NUVIHOME_STACKSIZE)
MODULE    = $(CONFIG_EXAMPLES_NUVIHOME)

MAINSRC = nuvihome_main.c
CSRCS   = globe.c fwu.c powertest.c
ASRCS   = globe_tex.S
CFLAGS += -I$(APPDIR)/examples/nuvigps
ifneq ($(CONFIG_EXAMPLES_NUVIBT),)
CSRCS  += phone.c
CFLAGS += -I$(APPDIR)/examples/nuvibt
endif

include $(APPDIR)/Application.mk
