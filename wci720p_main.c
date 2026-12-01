/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Native FreeBSD/GhostBSD USB driver entry point for Intelbras HD WCI720p
 * (VID: 0x1d6c, PID: 0x0103).
 */

#include <sys/param.h>
#include <sys/module.h>
#include <sys/kernel.h>
#include <sys/bus.h>
#include <sys/systm.h>
#include <sys/malloc.h>

#include "wci720p.h"

MALLOC_DEFINE(M_WCI720P, "wci720p", "Intelbras HD WCI720p UVC driver buffers");

struct mtx wci720p_client_mtx;
MTX_SYSINIT(wci720p_client_mtx, &wci720p_client_mtx, "wci720p_cl", MTX_DEF);

/*
 * Match strictly on Vendor 0x1d6c, Product 0x0103, Video Control interface
 * (Class 0x0e, SubClass 0x01). Audio interfaces (2 & 3, Class 0x01) are
 * intentionally NOT matched so FreeBSD's native snd_uaudio(4) driver
 * attaches to the microphone.
 */
static const STRUCT_USB_HOST_ID wci720p_devs[] = {
	{
		USB_VPI(WCI720P_VENDOR_ID, WCI720P_PRODUCT_ID, 0),
		USB_IFACE_CLASS(0x0e),		/* UICLASS_VIDEO */
		USB_IFACE_SUBCLASS(0x01),	/* Video Control */
	},
};

static device_probe_t	wci720p_probe;
static device_attach_t	wci720p_attach;
static device_detach_t	wci720p_detach;

static int
wci720p_probe(device_t dev)
{
	struct usb_attach_arg *uaa = device_get_ivars(dev);

	if (uaa->usb_mode != USB_MODE_HOST)
		return (ENXIO);

	if (usbd_lookup_id_by_uaa(wci720p_devs, sizeof(wci720p_devs), uaa) != 0)
		return (ENXIO);

	return (BUS_PROBE_SPECIFIC);
}

static int
wci720p_attach(device_t dev)
{
	struct usb_attach_arg *uaa = device_get_ivars(dev);
	struct wci720p_softc *sc = device_get_softc(dev);
	struct usb_interface *vs_iface;
	struct usb_interface_descriptor *vs_id;
	int err;

	/*
	 * Defend against spoofed USB devices advertising 1d6c:0103 without a
	 * valid Video Streaming interface at index 1.
	 */
	vs_iface = usbd_get_iface(uaa->device, WCI720P_IFACE_VS);
	if (vs_iface == NULL) {
		device_printf(dev, "missing Video Streaming interface %d\n",
		    WCI720P_IFACE_VS);
		return (ENXIO);
	}
	vs_id = usbd_get_interface_descriptor(vs_iface);
	if (vs_id == NULL || vs_id->bInterfaceClass != 0x0e ||
	    vs_id->bInterfaceSubClass != 0x02) {
		device_printf(dev,
		    "unexpected descriptor on interface %d (class=0x%02x sub=0x%02x)\n",
		    WCI720P_IFACE_VS,
		    vs_id != NULL ? vs_id->bInterfaceClass : 0,
		    vs_id != NULL ? vs_id->bInterfaceSubClass : 0);
		return (ENXIO);
	}

	sc->sc_dev = dev;
	sc->sc_udev = uaa->device;
	sc->sc_vc_iface_index = uaa->info.bIfaceIndex;
	sc->sc_vs_iface_index = WCI720P_IFACE_VS;

	device_set_usb_desc(dev);

	sx_init(&sc->sc_sx, "wci720p_sx");
	mtx_init(&sc->sc_mtx, "wci720p", NULL, MTX_DEF);
	cv_init(&sc->sc_cv, "wci720p_frame");
	TAILQ_INIT(&sc->sc_clients);
	TAILQ_INIT(&sc->sc_queued);
	TAILQ_INIT(&sc->sc_done);

	/*
	 * Claim Interface 1 (Video Streaming) as a child of Interface 0
	 * (Video Control). Interfaces 2 and 3 (Audio) remain free for
	 * snd_uaudio(4).
	 */
	usbd_set_parent_iface(uaa->device, sc->sc_vs_iface_index,
	    sc->sc_vc_iface_index);

	/* Put Video Streaming interface in zero-bandwidth Alt 0 */
	(void)usbd_set_alt_interface_index(sc->sc_udev,
	    sc->sc_vs_iface_index, 0);

	wci720p_uvc_init_defaults(sc);

	err = wci720p_v4l2_attach(sc);
	if (err != 0) {
		device_printf(dev, "failed to create V4L2 device: %d\n", err);
		cv_destroy(&sc->sc_cv);
		mtx_destroy(&sc->sc_mtx);
		sx_destroy(&sc->sc_sx);
		return (err);
	}

	device_printf(dev,
	    "Intelbras HD WCI720p (1d6c:0103) UVC 1.00 native driver ready\n");
	return (0);
}

static int
wci720p_detach(device_t dev)
{
	struct wci720p_softc *sc = device_get_softc(dev);

	/*
	 * 1. Mark detached and wake any threads blocked in read()/DQBUF/poll().
	 */
	sx_xlock(&sc->sc_sx);
	mtx_lock(&sc->sc_mtx);
	sc->sc_detached = 1;
	cv_broadcast(&sc->sc_cv);
	selwakeup(&sc->sc_selinfo);
	mtx_unlock(&sc->sc_mtx);
	sx_xunlock(&sc->sc_sx);

	/*
	 * 2. Destroy /dev/videoN FIRST so devfs drains all threads currently
	 *    executing inside cdevsw callbacks before we tear down USB/buffers.
	 */
	wci720p_v4l2_detach(sc);

	/*
	 * 3. Unlink any remaining open cdevpriv clients so their eventual
	 *    close() destructors will not dereference this softc.
	 */
	wci720p_detach_clients(sc);

	/*
	 * 4. Stop USB transfers and release the driver's buffer references.
	 *    Any pages still mmap()'d by userland stay pinned until munmap().
	 */
	sx_xlock(&sc->sc_sx);
	wci720p_uvc_stop_streaming(sc);
	wci720p_free_buffers(sc);
	sc->sc_owner = NULL;
	sx_xunlock(&sc->sc_sx);

	seldrain(&sc->sc_selinfo);
	cv_destroy(&sc->sc_cv);
	mtx_destroy(&sc->sc_mtx);
	sx_destroy(&sc->sc_sx);

	return (0);
}

static device_method_t wci720p_methods[] = {
	DEVMETHOD(device_probe,		wci720p_probe),
	DEVMETHOD(device_attach,	wci720p_attach),
	DEVMETHOD(device_detach,	wci720p_detach),
	DEVMETHOD_END
};

static driver_t wci720p_driver = {
	.name    = "wci720p",
	.methods = wci720p_methods,
	.size    = sizeof(struct wci720p_softc),
};

#if __FreeBSD_version >= 1400058
DRIVER_MODULE(wci720p, uhub, wci720p_driver, NULL, NULL);
#else
static devclass_t wci720p_devclass;
DRIVER_MODULE(wci720p, uhub, wci720p_driver, wci720p_devclass, NULL, NULL);
#endif

MODULE_DEPEND(wci720p, usb, 1, 1, 1);
MODULE_VERSION(wci720p, 1);
USB_PNP_HOST_INFO(wci720p_devs);
