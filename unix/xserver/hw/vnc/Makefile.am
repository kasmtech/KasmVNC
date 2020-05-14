KASMVNC_SRCDIR=${top_srcdir}/../..
KASMVNC_BUILDDIR=${KASMVNC_SRCDIR}

KASMVNC_TLS_LIBS = -lssl -lcrypto
KASMVNC_WEBP_LIBS = -lwebp -lsharpyuv
-include $(KASMVNC_BUILDDIR)/kasmvnc-static-runtime.mk
-include $(KASMVNC_BUILDDIR)/kasmvnc-static-desktop.mk

RFB_LIB=$(KASMVNC_BUILDDIR)/common/rfb/librfb.la
RDR_LIB=$(KASMVNC_BUILDDIR)/common/rdr/librdr.la
OS_LIB=$(KASMVNC_BUILDDIR)/common/os/libos.la
NETWORK_LIB=$(KASMVNC_BUILDDIR)/common/network/libnetwork.la
XREGION_LIB=$(KASMVNC_BUILDDIR)/common/Xregion/libXregion.la
UNIXCOMMON_LIB=$(KASMVNC_BUILDDIR)/unix/common/libunixcommon.la
COMMON_LIBS=$(NETWORK_LIB) $(RFB_LIB) $(RDR_LIB) $(XREGION_LIB) $(OS_LIB) $(UNIXCOMMON_LIB) $(NETWORK_LIB) $(RDR_LIB) $(OS_LIB)

noinst_LTLIBRARIES = libvnccommon.la

HDRS = vncExtInit.h vncHooks.h \
	vncBlockHandler.h vncSelection.h \
	XorgGlue.h XserverDesktop.h xorg-version.h \
	Input.h RFBGlue.h vncAtSpi.h

libvnccommon_la_SOURCES = $(HDRS) \
	vncExt.c vncExtInit.cc vncHooks.c vncSelection.c \
	vncBlockHandler.c XorgGlue.c RandrGlue.c RFBGlue.cc XserverDesktop.cc \
	Input.c InputXKB.c qnum_to_xorgevdev.c qnum_to_xorgkbd.c \
	vncAtSpi.c

libvnccommon_la_CPPFLAGS = $(KASMVNC_RUNTIME_CPPFLAGS) -std=c++20 -DVENDOR_RELEASE="$(VENDOR_RELEASE)" -I$(KASMVNC_SRCDIR)/unix/common \
	-DVENDOR_STRING="\"$(VENDOR_STRING)\"" -I$(KASMVNC_SRCDIR)/common -UHAVE_CONFIG_H \
	$(if $(ATSPI_DEBUG),-DATSPI_DEBUG=$(ATSPI_DEBUG)) \
	-I$(KASMVNC_SRCDIR)/unix/vncconfig $(XVNC_CPPFLAGS) ${XSERVERLIBS_CFLAGS} $(shell pkg-config --cflags libavcodec libavformat libavutil libswscale 2>/dev/null || echo "") -I$(includedir) \
	-I$(top_srcdir)/include \
	$(shell pkg-config --cflags atspi-2 dbus-1 2>/dev/null || echo "")

bin_PROGRAMS = Xvnc

man1_MANS = Xvnc.man

Xvnc_SOURCES = xvnc.c dri3.c \
	$(top_srcdir)/Xi/stubs.c $(top_srcdir)/mi/miinitext.c \
	$(top_srcdir)/fb/fbcmap_mi.c buildtime.c

if DRI3
XVNC_SYS_LIBS += -lgbm
endif

# Xvnc contains no C++ sources so automake doesn't understand that we
# need to use the C++ compiler to link things. This is the upstream
# recommendation for coaxing automake.
nodist_EXTRA_Xvnc_SOURCES = dummy.cxx

Xvnc_CPPFLAGS = $(XVNC_CPPFLAGS) -DKASMVNC -DNO_MODULE_EXTS \
	-UHAVE_CONFIG_H \
	-DXVNCEXTRAVERSION="\".$(KASMVNC_COMMIT_ID)\"" \
	-DXFree86Server -DVENDOR_RELEASE="$(VENDOR_RELEASE)" \
	-DVENDOR_STRING="\"$(VENDOR_STRING)\"" -I$(KASMVNC_SRCDIR)/common -I$(KASMVNC_SRCDIR)/unix/common \
	-I$(top_srcdir)/include ${XSERVERLIBS_CFLAGS} -I$(includedir) \
	-I$(top_srcdir)/dri3 @LIBDRM_CFLAGS@

Xvnc_LDADD = $(XVNC_LIBS) libvnccommon.la $(COMMON_LIBS) \
	$(XSERVER_LIBS) $(XSERVER_SYS_LIBS) $(XVNC_SYS_LIBS) -lX11 $(KASMVNC_WEBP_LIBS) $(KASMVNC_TLS_LIBS) -lcrypt \
	-lfreetype -lstatgrab -latspi -ldbus-1 -lgobject-2.0 -lglib-2.0 -lpthread

Xvnc_LDFLAGS = $(LD_EXPORT_SYMBOLS_FLAG) -fopenmp $(KASMVNC_RUNTIME_LDFLAGS)

libvnc_la_LTLIBRARIES = libvnc.la
libvnc_ladir = $(moduledir)/extensions

libvnc_la_SOURCES = vncModule.c

# See Xvnc magic above
nodist_EXTRA_libvnc_la_SOURCES = dummy.cxx

libvnc_la_CPPFLAGS = $(XVNC_CPPFLAGS) -I$(KASMVNC_SRCDIR)/common -UHAVE_CONFIG_H \
	-I$(KASMVNC_SRCDIR)/unix/common \
	-I$(top_srcdir)/hw/xfree86/common \
	-I$(top_srcdir)/hw/xfree86/os-support \
	-I$(top_srcdir)/hw/xfree86/os-support/bus \
	-I$(top_srcdir)/include \
	${XSERVERLIBS_CFLAGS} -I$(includedir)

libvnc_la_LDFLAGS = -module -avoid-version -Wl,-z,now $(KASMVNC_RUNTIME_LDFLAGS)

libvnc_la_LIBADD = libvnccommon.la $(COMMON_LIBS) -latspi -ldbus-1 -lgobject-2.0 -lglib-2.0 -lpthread

EXTRA_DIST = Xvnc.man
