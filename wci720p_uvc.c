/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * UVC 1.00 USB protocol engine and Isochronous streaming reassembler
 * for Intelbras HD WCI720p (1d6c:0103).
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/bus.h>
#include <sys/endian.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <sys/condvar.h>
#include <sys/proc.h>

#include "wci720p.h"

/*
 * Exact frame tables extracted from Intelbras HD WCI720p (1d6c:0103)
 * USB descriptors (duplicate bFrameIndex=5 1280x720 entries omitted).
 */
static const struct wci720p_frame_desc wci720p_mjpeg_frames[] = {
	{ 1,  640, 360,  460800,  333333, 3, { 333333, 400000, 666666 } },
	{ 2,  640, 480,  614400,  333333, 3, { 333333, 400000, 666666 } },
	{ 3,  800, 600,  960000,  333333, 3, { 333333, 400000, 666666 } },
	{ 4, 1280, 720, 1843200,  333333, 3, { 333333, 400000, 666666 } },
};

static const struct wci720p_frame_desc wci720p_yuyv_frames[] = {
	{ 1,  640, 360,  460800,  333333, 3, {  333333,  400000,  666666 } },
	{ 2,  640, 480,  614400,  333333, 3, {  333333,  400000,  666666 } },
	{ 3,  800, 600,  960000,  500000, 3, {  500000,  666666, 1000000 } },
	{ 4, 1280, 720, 1843200, 1000000, 2, { 1000000, 2000000,       0 } },
};

static const struct wci720p_frame_desc wci720p_h264_frames[] = {
	{ 1,  640, 360,  460800,  333333, 3, { 333333, 400000, 666666 } },
	{ 2,  640, 480,  614400,  333333, 3, { 333333, 400000, 666666 } },
	{ 3,  800, 600,  960000,  333333, 3, { 333333, 400000, 666666 } },
	{ 4, 1280, 720, 1843200,  333333, 3, { 333333, 400000, 666666 } },
};

const struct wci720p_format_desc wci720p_formats[WCI720P_NUM_FORMATS] = {
	{
		.uvc_format_index = 1,
		.pixelformat      = V4L2_PIX_FMT_MJPEG,
		.flags            = V4L2_FMT_FLAG_COMPRESSED,
		.bpp              = 0,
		.name             = "Motion-JPEG",
		.num_frames       = nitems(wci720p_mjpeg_frames),
		.frames           = wci720p_mjpeg_frames,
	},
	{
		.uvc_format_index = 2,
		.pixelformat      = V4L2_PIX_FMT_YUYV,
		.flags            = 0,
		.bpp              = 16,
		.name             = "YUYV 4:2:2",
		.num_frames       = nitems(wci720p_yuyv_frames),
		.frames           = wci720p_yuyv_frames,
	},
	{
		.uvc_format_index = 3,
		.pixelformat      = V4L2_PIX_FMT_H264,
		.flags            = V4L2_FMT_FLAG_COMPRESSED,
		.bpp              = 0,
		.name             = "H.264",
		.num_frames       = nitems(wci720p_h264_frames),
		.frames           = wci720p_h264_frames,
	},
};

/*
 * Alternate settings for Interface 1 (EP 0x83 Isochronous IN),
 * ordered from lowest bandwidth to highest bandwidth.
 */
static const struct wci720p_altsetting wci720p_alts[WCI720P_NUM_ALTSETTINGS] = {
	{ 8,  128 },	/* 1x  128 bytes */
	{ 7,  256 },	/* 1x  256 bytes */
	{ 6,  512 },	/* 1x  512 bytes */
	{ 5,  768 },	/* 1x  768 bytes */
	{ 4, 1024 },	/* 1x 1024 bytes */
	{ 3, 1536 },	/* 3x  512 bytes */
	{ 2, 2304 },	/* 3x  768 bytes */
	{ 1, 3072 },	/* 3x 1024 bytes */
};

/*
 * UVC Controls exposed by Unit 1 (Camera Sensor) and Unit 2 (Processing Unit).
 */
const struct wci720p_ctrl_desc wci720p_controls[] = {
	{
		V4L2_CID_BRIGHTNESS, V4L2_CTRL_TYPE_INTEGER, "Brightness",
		WCI720P_ENTITY_PU, UVC_PU_BRIGHTNESS_CONTROL, 2, 1
	},
	{
		V4L2_CID_CONTRAST, V4L2_CTRL_TYPE_INTEGER, "Contrast",
		WCI720P_ENTITY_PU, UVC_PU_CONTRAST_CONTROL, 2, 0
	},
	{
		V4L2_CID_SATURATION, V4L2_CTRL_TYPE_INTEGER, "Saturation",
		WCI720P_ENTITY_PU, UVC_PU_SATURATION_CONTROL, 2, 0
	},
	{
		V4L2_CID_SHARPNESS, V4L2_CTRL_TYPE_INTEGER, "Sharpness",
		WCI720P_ENTITY_PU, UVC_PU_SHARPNESS_CONTROL, 2, 0
	},
	{
		V4L2_CID_GAIN, V4L2_CTRL_TYPE_INTEGER, "Gain",
		WCI720P_ENTITY_PU, UVC_PU_GAIN_CONTROL, 2, 0
	},
	{
		V4L2_CID_POWER_LINE_FREQUENCY, V4L2_CTRL_TYPE_MENU,
		"Power Line Frequency",
		WCI720P_ENTITY_PU, UVC_PU_POWER_LINE_FREQ_CONTROL, 1, 0
	},
	{
		V4L2_CID_AUTO_WHITE_BALANCE, V4L2_CTRL_TYPE_BOOLEAN,
		"White Balance, Automatic",
		WCI720P_ENTITY_PU, UVC_PU_WB_TEMP_AUTO_CONTROL, 1, 0
	},
	{
		V4L2_CID_WHITE_BALANCE_TEMPERATURE, V4L2_CTRL_TYPE_INTEGER,
		"White Balance Temperature",
		WCI720P_ENTITY_PU, UVC_PU_WB_TEMP_CONTROL, 2, 0
	},
	{
		V4L2_CID_EXPOSURE_AUTO, V4L2_CTRL_TYPE_MENU, "Auto Exposure",
		WCI720P_ENTITY_CAMERA, UVC_CT_AE_MODE_CONTROL, 1, 0
	},
	{
		V4L2_CID_EXPOSURE_ABSOLUTE, V4L2_CTRL_TYPE_INTEGER,
		"Exposure Time, Absolute",
		WCI720P_ENTITY_CAMERA, UVC_CT_EXPOSURE_TIME_ABS_CTRL, 4, 0
	},
};

const size_t wci720p_num_controls = nitems(wci720p_controls);

static void wci720p_isoc_callback(struct usb_xfer *xfer, usb_error_t error);

static const struct usb_config wci720p_isoc_config[WCI720P_ISOC_XFERS] = {
	[0] = {
		.type      = UE_ISOCHRONOUS,
		.endpoint  = WCI720P_EP_ISOC_IN,
		.direction = UE_DIR_IN,
		.bufsize   = 0,	/* Auto-computed from frames * wMaxPacketSize */
		.frames    = WCI720P_ISOC_FRAMES,
		.flags     = {
			.short_xfer_ok = 1,
		},
		.callback  = wci720p_isoc_callback,
	},
	[1] = {
		.type      = UE_ISOCHRONOUS,
		.endpoint  = WCI720P_EP_ISOC_IN,
		.direction = UE_DIR_IN,
		.bufsize   = 0,
		.frames    = WCI720P_ISOC_FRAMES,
		.flags     = {
			.short_xfer_ok = 1,
		},
		.callback  = wci720p_isoc_callback,
	},
};

int
wci720p_uvc_init_defaults(struct wci720p_softc *sc)
{
	/* Default to MJPEG 1280x720 @ 30fps (matches firmware default) */
	sc->sc_cur_fmt = &wci720p_formats[0];
	sc->sc_cur_frame = &sc->sc_cur_fmt->frames[3];
	sc->sc_cur_interval = sc->sc_cur_frame->default_interval;
	return (0);
}

/*
 * Issue a UVC class-specific control transfer (GET_* or SET_*).
 * Must be called with sc->sc_sx held and sc->sc_mtx unlocked.
 */
static int
wci720p_uvc_req(struct wci720p_softc *sc, uint8_t req_code, uint8_t cs,
    uint8_t entity, uint8_t iface, void *data, uint16_t len)
{
	struct usb_device_request req;
	usb_error_t err;
	uint16_t actlen = 0;

	sx_assert(&sc->sc_sx, SA_XLOCKED);

	if (sc->sc_detached)
		return (ENXIO);

	req.bmRequestType = (req_code & 0x80) ?
	    (UT_READ_CLASS_INTERFACE) : (UT_WRITE_CLASS_INTERFACE);
	req.bRequest = req_code;
	USETW(req.wValue, (uint16_t)cs << 8);
	USETW(req.wIndex, ((uint16_t)entity << 8) | iface);
	USETW(req.wLength, len);

	err = usbd_do_request_flags(sc->sc_udev, NULL, &req, data,
	    0, &actlen, 1000);
	if (err != USB_ERR_NORMAL_COMPLETION || actlen != len) {
		if (ppsratecheck(&sc->sc_err_last, &sc->sc_err_cur, 5)) {
			device_printf(sc->sc_dev,
			    "UVC req 0x%02x cs=0x%02x entity=%u iface=%u "
			    "failed: %s (actlen=%u/%u)\n",
			    req_code, cs, entity, iface, usbd_errstr(err),
			    actlen, len);
		}
		return (EIO);
	}
	return (0);
}

int
wci720p_uvc_ctrl_query(struct wci720p_softc *sc,
    const struct wci720p_ctrl_desc *cd, uint8_t req, int32_t *val)
{
	uint8_t buf[4] = { 0, 0, 0, 0 };
	int err;

	err = wci720p_uvc_req(sc, req, cd->selector, cd->entity,
	    WCI720P_IFACE_VC, buf, cd->size);
	if (err != 0)
		return (err);

	switch (cd->size) {
	case 1:
		*val = cd->is_signed ? (int8_t)buf[0] : (int32_t)buf[0];
		break;
	case 2:
		*val = cd->is_signed ?
		    (int16_t)le16dec(buf) : (int32_t)le16dec(buf);
		break;
	case 4:
		*val = (int32_t)le32dec(buf);
		break;
	default:
		return (EINVAL);
	}
	return (0);
}

int
wci720p_uvc_ctrl_set(struct wci720p_softc *sc,
    const struct wci720p_ctrl_desc *cd, int32_t val)
{
	uint8_t buf[4] = { 0, 0, 0, 0 };

	switch (cd->size) {
	case 1:
		buf[0] = (uint8_t)(val & 0xff);
		break;
	case 2:
		le16enc(buf, (uint16_t)(val & 0xffff));
		break;
	case 4:
		le32enc(buf, (uint32_t)val);
		break;
	default:
		return (EINVAL);
	}

	return (wci720p_uvc_req(sc, UVC_SET_CUR, cd->selector, cd->entity,
	    WCI720P_IFACE_VC, buf, cd->size));
}

/*
 * Negotiate UVC 1.00 Probe & Commit with retry logic for Fullhan 1d6c:0103.
 */
static int
wci720p_uvc_probe_commit(struct wci720p_softc *sc)
{
	struct uvc_streaming_control ctrl;
	int attempt, err;

	for (attempt = 0; attempt < 3; attempt++) {
		memset(&ctrl, 0, sizeof(ctrl));
		ctrl.bmHint = htole16(0x0001); /* Keep dwFrameInterval fixed */
		ctrl.bFormatIndex = sc->sc_cur_fmt->uvc_format_index;
		ctrl.bFrameIndex = sc->sc_cur_frame->uvc_frame_index;
		ctrl.dwFrameInterval = htole32(sc->sc_cur_interval);

		err = wci720p_uvc_req(sc, UVC_SET_CUR, UVC_VS_PROBE_CONTROL,
		    0, WCI720P_IFACE_VS, &ctrl, sizeof(ctrl));
		if (err != 0) {
			pause("wci720p_prb", hz / 20);
			continue;
		}

		err = wci720p_uvc_req(sc, UVC_GET_CUR, UVC_VS_PROBE_CONTROL,
		    0, WCI720P_IFACE_VS, &ctrl, sizeof(ctrl));
		if (err != 0) {
			pause("wci720p_prb", hz / 20);
			continue;
		}

		err = wci720p_uvc_req(sc, UVC_SET_CUR, UVC_VS_COMMIT_CONTROL,
		    0, WCI720P_IFACE_VS, &ctrl, sizeof(ctrl));
		if (err == 0) {
			sc->sc_ctrl = ctrl;
			return (0);
		}
		pause("wci720p_cmt", hz / 20);
	}

	return (EIO);
}

/*
 * Select the smallest alternate setting whose max packet size satisfies
 * dwMaxPayloadTransferSize reported by the camera.
 */
static void
wci720p_select_altsetting(struct wci720p_softc *sc, uint8_t *alt_out,
    uint16_t *mps_out)
{
	uint32_t req_psize = le32toh(sc->sc_ctrl.dwMaxPayloadTransferSize);
	size_t i;

	if (req_psize == 0 || req_psize > 3072) {
		/*
		 * Fallback if firmware reports 0 or invalid payload size:
		 * use Alt 1 (3072 bytes/uframe) for uncompressed YUYV and
		 * Alt 3 (1536 bytes/uframe) for MJPEG/H.264.
		 */
		if (sc->sc_cur_fmt->pixelformat == V4L2_PIX_FMT_YUYV) {
			*alt_out = 1;
			*mps_out = 3072;
		} else {
			*alt_out = 3;
			*mps_out = 1536;
		}
		return;
	}

	for (i = 0; i < WCI720P_NUM_ALTSETTINGS; i++) {
		if (wci720p_alts[i].max_packet_size >= req_psize) {
			*alt_out = wci720p_alts[i].alt_index;
			*mps_out = wci720p_alts[i].max_packet_size;
			return;
		}
	}

	/* Highest available bandwidth */
	*alt_out = 1;
	*mps_out = 3072;
}

/*
 * Complete the currently active frame buffer and wake up waiting readers.
 * Called with sc->sc_mtx held.
 */
static void
wci720p_finish_frame(struct wci720p_softc *sc, int error_flag)
{
	struct wci720p_buffer *buf = sc->sc_active_buf;

	if (buf == NULL)
		return;

	sc->sc_active_buf = NULL;

	if (error_flag || buf->bytesused == 0) {
		/* Recycle buffer to the back of the queued list on drop */
		buf->bytesused = 0;
		buf->state = WCI720P_BUF_QUEUED;
		buf->flags = V4L2_BUF_FLAG_QUEUED;
		TAILQ_INSERT_TAIL(&sc->sc_queued, buf, entry);
		return;
	}

	microtime(&buf->timestamp);
	buf->sequence = sc->sc_sequence++;
	buf->state = WCI720P_BUF_DONE;
	buf->flags = V4L2_BUF_FLAG_DONE | V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;

	TAILQ_INSERT_TAIL(&sc->sc_done, buf, entry);
	cv_broadcast(&sc->sc_cv);
	selwakeup(&sc->sc_selinfo);
}

/*
 * Obtain a destination buffer for the current frame.
 * Called with sc->sc_mtx held.
 */
static struct wci720p_buffer *
wci720p_get_active_buf(struct wci720p_softc *sc)
{
	struct wci720p_buffer *buf;

	if (sc->sc_active_buf != NULL)
		return (sc->sc_active_buf);

	buf = TAILQ_FIRST(&sc->sc_queued);
	if (buf == NULL)
		return (NULL);

	TAILQ_REMOVE(&sc->sc_queued, buf, entry);
	buf->bytesused = 0;
	buf->state = WCI720P_BUF_ACTIVE;
	buf->flags = 0;
	sc->sc_active_buf = buf;
	return (buf);
}

/*
 * Decode a single UVC isochronous packet and append its payload to the
 * active V4L2 frame buffer.
 * Called with sc->sc_mtx held.
 */
static void
wci720p_decode_packet(struct wci720p_softc *sc, struct usb_page_cache *pc,
    usb_frlength_t len)
{
	uint8_t hdr[2];
	uint8_t hlen, flags, fid;
	usb_frlength_t payload_len;
	struct wci720p_buffer *buf;

	if (len < 2)
		return;

	usbd_copy_out(pc, 0, hdr, 2);
	hlen = hdr[0];
	flags = hdr[1];

	if (hlen < 2 || hlen > len)
		return;

	/* Ignore still-image packets */
	if (flags & UVC_STREAM_STI)
		return;

	fid = flags & UVC_STREAM_FID;

	/* Detect Frame ID toggle (start of a new frame) */
	if (sc->sc_fid_valid && fid != sc->sc_last_fid) {
		if (sc->sc_active_buf != NULL)
			wci720p_finish_frame(sc, sc->sc_drop_frame);
		sc->sc_drop_frame = 0;
	}
	sc->sc_last_fid = fid;
	sc->sc_fid_valid = 1;

	if (flags & UVC_STREAM_ERR) {
		sc->sc_drop_frame = 1;
		return;
	}

	payload_len = len - hlen;
	if (payload_len > 0 && !sc->sc_drop_frame) {
		buf = wci720p_get_active_buf(sc);
		if (buf != NULL && buf->mem != NULL && buf->mem->vaddr != NULL) {
			if (buf->bytesused <= buf->mem->alloc_size &&
			    payload_len <= buf->mem->alloc_size - buf->bytesused) {
				usbd_copy_out(pc, hlen,
				    (uint8_t *)buf->mem->vaddr + buf->bytesused,
				    payload_len);
				buf->bytesused += payload_len;
			} else {
				/* Frame overflow: drop and resync on next FID */
				sc->sc_drop_frame = 1;
			}
		}
	}

	if (flags & UVC_STREAM_EOF) {
		wci720p_finish_frame(sc, sc->sc_drop_frame);
		sc->sc_drop_frame = 0;
	}
}

/*
 * FreeBSD USB Isochronous transfer callback.
 * Invoked by the USB stack with sc->sc_mtx held.
 */
static void
wci720p_isoc_callback(struct usb_xfer *xfer, usb_error_t error)
{
	struct wci720p_softc *sc = usbd_xfer_softc(xfer);
	struct usb_page_cache *pc;
	usb_frlength_t len;
	int actlen, sumlen, aframes, nframes, i;

	switch (USB_GET_STATE(xfer)) {
	case USB_ST_TRANSFERRED:
		usbd_xfer_status(xfer, &actlen, &sumlen, &aframes, &nframes);
		if (aframes > WCI720P_ISOC_FRAMES)
			aframes = WCI720P_ISOC_FRAMES;
		for (i = 0; i < aframes; i++) {
			len = usbd_xfer_frame_len(xfer, i);
			if (len == 0 || len > sc->sc_max_pkt_size)
				continue;
			pc = usbd_xfer_get_frame(xfer, i);
			wci720p_decode_packet(sc, pc, len);
		}
		/* FALLTHROUGH */

	case USB_ST_SETUP:
tr_setup:
		if (!sc->sc_streaming || sc->sc_detached)
			break;

		usbd_xfer_set_frames(xfer, WCI720P_ISOC_FRAMES);
		for (i = 0; i < WCI720P_ISOC_FRAMES; i++)
			usbd_xfer_set_frame_len(xfer, i, sc->sc_max_pkt_size);
		usbd_transfer_submit(xfer);
		break;

	default:
		if (error != USB_ERR_CANCELLED &&
		    sc->sc_streaming && !sc->sc_detached) {
			goto tr_setup;
		}
		break;
	}
}

/*
 * Start UVC streaming: Probe/Commit, select AltSetting, setup & start ISOC xfers.
 * Must be called with sc->sc_sx held and sc->sc_mtx unlocked.
 */
int
wci720p_uvc_start_streaming(struct wci720p_softc *sc)
{
	uint8_t alt_idx, ifaces[WCI720P_ISOC_XFERS];
	uint16_t mps;
	usb_error_t uerr;
	int err, i;

	sx_assert(&sc->sc_sx, SA_XLOCKED);

	if (sc->sc_detached)
		return (ENXIO);
	if (sc->sc_streaming)
		return (0);

	/* Ensure interface 1 is in zero-bandwidth Alt 0 before probing */
	(void)usbd_set_alt_interface_index(sc->sc_udev,
	    sc->sc_vs_iface_index, 0);

	err = wci720p_uvc_probe_commit(sc);
	if (err != 0)
		return (err);

	wci720p_select_altsetting(sc, &alt_idx, &mps);

	uerr = usbd_set_alt_interface_index(sc->sc_udev,
	    sc->sc_vs_iface_index, alt_idx);
	if (uerr != USB_ERR_NORMAL_COMPLETION) {
		device_printf(sc->sc_dev,
		    "Failed to set altsetting %u: %s\n",
		    alt_idx, usbd_errstr(uerr));
		return (EIO);
	}

	for (i = 0; i < WCI720P_ISOC_XFERS; i++)
		ifaces[i] = sc->sc_vs_iface_index;

	uerr = usbd_transfer_setup(sc->sc_udev, ifaces, sc->sc_xfer,
	    wci720p_isoc_config, WCI720P_ISOC_XFERS, sc, &sc->sc_mtx);
	if (uerr != USB_ERR_NORMAL_COMPLETION) {
		device_printf(sc->sc_dev,
		    "usbd_transfer_setup failed: %s\n", usbd_errstr(uerr));
		(void)usbd_set_alt_interface_index(sc->sc_udev,
		    sc->sc_vs_iface_index, 0);
		return (EIO);
	}

	mtx_lock(&sc->sc_mtx);
	sc->sc_cur_alt = alt_idx;
	sc->sc_max_pkt_size = mps;
	sc->sc_fid_valid = 0;
	sc->sc_drop_frame = 0;
	sc->sc_sequence = 0;
	sc->sc_streaming = 1;

	for (i = 0; i < WCI720P_ISOC_XFERS; i++)
		usbd_transfer_start(sc->sc_xfer[i]);
	mtx_unlock(&sc->sc_mtx);

	return (0);
}

/*
 * Stop UVC streaming, drain USB transfers, and return Interface 1 to Alt 0.
 * Must be called with sc->sc_sx held and sc->sc_mtx unlocked.
 */
void
wci720p_uvc_stop_streaming(struct wci720p_softc *sc)
{
	struct wci720p_buffer *buf;
	int i;

	sx_assert(&sc->sc_sx, SA_XLOCKED);

	mtx_lock(&sc->sc_mtx);
	if (!sc->sc_streaming) {
		mtx_unlock(&sc->sc_mtx);
		return;
	}
	sc->sc_streaming = 0;
	for (i = 0; i < WCI720P_ISOC_XFERS; i++) {
		if (sc->sc_xfer[i] != NULL)
			usbd_transfer_stop(sc->sc_xfer[i]);
	}
	cv_broadcast(&sc->sc_cv);
	selwakeup(&sc->sc_selinfo);
	mtx_unlock(&sc->sc_mtx);

	/* Tear down transfers synchronously (drains any running callbacks) */
	usbd_transfer_unsetup(sc->sc_xfer, WCI720P_ISOC_XFERS);

	if (!sc->sc_detached) {
		(void)usbd_set_alt_interface_index(sc->sc_udev,
		    sc->sc_vs_iface_index, 0);
	}

	/* Return all active/queued/done buffers to IDLE */
	mtx_lock(&sc->sc_mtx);
	sc->sc_active_buf = NULL;
	while ((buf = TAILQ_FIRST(&sc->sc_queued)) != NULL)
		TAILQ_REMOVE(&sc->sc_queued, buf, entry);
	while ((buf = TAILQ_FIRST(&sc->sc_done)) != NULL)
		TAILQ_REMOVE(&sc->sc_done, buf, entry);
	for (i = 0; i < (int)sc->sc_num_bufs; i++) {
		sc->sc_bufs[i].state = WCI720P_BUF_IDLE;
		sc->sc_bufs[i].flags = 0;
		sc->sc_bufs[i].bytesused = 0;
	}
	mtx_unlock(&sc->sc_mtx);
}
