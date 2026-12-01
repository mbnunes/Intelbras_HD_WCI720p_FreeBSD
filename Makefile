# Native FreeBSD / GhostBSD kernel module Makefile for Intelbras HD WCI720p

KMOD=	wci720p
SRCS=	wci720p_main.c wci720p_uvc.c wci720p_v4l2.c
SRCS+=	bus_if.h device_if.h usb_if.h opt_usb.h

CFLAGS+= -Wall -Wextra -Wno-unused-parameter

.include <bsd.kmod.mk>
