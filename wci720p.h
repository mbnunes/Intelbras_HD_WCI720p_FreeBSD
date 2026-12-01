/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Native FreeBSD/GhostBSD kernel driver for Intelbras HD WCI720p
 * USB ID: 1d6c:0103 (Fullhan UVC 1.00 Video + UAC 1.00 Audio)
 *
 * Audio interfaces (2 & 3) are intentionally left unclaimed so FreeBSD's
 * native snd_uaudio(4) driver attaches to the built-in microphone.
 */

#ifndef _WCI720P_H_
#define _WCI720P_H_

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/bus.h>
#include <sys/conf.h>
#include <sys/condvar.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/queue.h>
#include <sys/refcount.h>
#include <sys/selinfo.h>
#include <sys/sx.h>
#include <sys/time.h>

#include <dev/usb/usb.h>
#include <dev/usb/usbdi.h>
#include <dev/usb/usbdi_util.h>

#include "wci720p_v4l2_abi.h"

/* USB identification */
#define WCI720P_VENDOR_ID		0x1d6c
#define WCI720P_PRODUCT_ID		0x0103

/* USB Video Class (UVC 1.00) interface numbers on 1d6c:0103 */
#define WCI720P_IFACE_VC		0	/* Video Control */
#define WCI720P_IFACE_VS		1	/* Video Streaming */

/* UVC Entity IDs from device descriptor */
#define WCI720P_ENTITY_CAMERA		1	/* Input Terminal (Camera Sensor) */
#define WCI720P_ENTITY_PU		2	/* Processing Unit (11-byte quirk) */
#define WCI720P_ENTITY_XU		3	/* Fullhan Extension Unit */
#define WCI720P_ENTITY_OUT		4	/* Output Terminal */

/* Video Streaming Isochronous IN endpoint */
#define WCI720P_EP_ISOC_IN		0x83

/* UVC 1.00 Class-Specific Request Codes */
#define UVC_SET_CUR			0x01
#define UVC_GET_CUR			0x81
#define UVC_GET_MIN			0x82
#define UVC_GET_MAX			0x83
#define UVC_GET_RES			0x84
#define UVC_GET_LEN			0x85
#define UVC_GET_INFO			0x86
#define UVC_GET_DEF			0x87

/* VideoStreaming Interface Control Selectors */
#define UVC_VS_PROBE_CONTROL		0x01
#define UVC_VS_COMMIT_CONTROL		0x02

/* Camera Terminal Control Selectors (Unit 1) */
#define UVC_CT_AE_MODE_CONTROL		0x02
#define UVC_CT_EXPOSURE_TIME_ABS_CTRL	0x04

/* Processing Unit Control Selectors (Unit 2) */
#define UVC_PU_BRIGHTNESS_CONTROL	0x02
#define UVC_PU_CONTRAST_CONTROL		0x03
#define UVC_PU_GAIN_CONTROL		0x04
#define UVC_PU_POWER_LINE_FREQ_CONTROL	0x05
#define UVC_PU_SATURATION_CONTROL	0x07
#define UVC_PU_SHARPNESS_CONTROL	0x08
#define UVC_PU_WB_TEMP_CONTROL		0x0a
#define UVC_PU_WB_TEMP_AUTO_CONTROL	0x0b

/* UVC Payload Header flags */
#define UVC_STREAM_FID			(1 << 0)
#define UVC_STREAM_EOF			(1 << 1)
#define UVC_STREAM_PTS			(1 << 2)
#define UVC_STREAM_SCR			(1 << 3)
#define UVC_STREAM_RES			(1 << 4)
#define UVC_STREAM_STI			(1 << 5)
#define UVC_STREAM_ERR			(1 << 6)
#define UVC_STREAM_EOH			(1 << 7)

/* UVC 1.00 Probe & Commit Control block (26 bytes, little-endian) */
struct uvc_streaming_control {
	uint16_t bmHint;
	uint8_t  bFormatIndex;
	uint8_t  bFrameIndex;
	uint32_t dwFrameInterval;
	uint16_t wKeyFrameRate;
	uint16_t wPFrameRate;
	uint16_t wCompQuality;
	uint16_t wCompWindowSize;
	uint16_t wDelay;
	uint32_t dwMaxVideoFrameSize;
	uint32_t dwMaxPayloadTransferSize;
} __packed;

/* Isochronous transfer configuration */
#define WCI720P_ISOC_XFERS		2	/* Double-buffered USB transfers */
#define WCI720P_ISOC_FRAMES		64	/* Microframes per transfer (8 ms) */

/* V4L2 buffer pool limits */
#define WCI720P_MAX_BUFFERS		8
#define WCI720P_DEFAULT_BUFFERS		4
#define WCI720P_MAX_FRAME_SIZE		(1280 * 720 * 2) /* 1,843,200 bytes */

/* Format & frame descriptor tables (exact match to 1d6c:0103 descriptors) */
#define WCI720P_NUM_FORMATS		3
#define WCI720P_MAX_FRAME_SIZES		4	/* Deduplicated unique resolutions */
#define WCI720P_MAX_INTERVALS		3
#define WCI720P_NUM_ALTSETTINGS		8	/* Alt 1..8 */

struct wci720p_frame_desc {
	uint8_t  uvc_frame_index;
	uint32_t width;
	uint32_t height;
	uint32_t max_frame_size;
	uint32_t default_interval;	/* in 100 ns units */
	uint8_t  num_intervals;
	uint32_t intervals[WCI720P_MAX_INTERVALS];
};

struct wci720p_format_desc {
	uint8_t  uvc_format_index;
	uint32_t pixelformat;
	uint32_t flags;
	uint8_t  bpp;
	const char *name;
	uint8_t  num_frames;
	const struct wci720p_frame_desc *frames;
};

struct wci720p_altsetting {
	uint8_t  alt_index;		/* bAlternateSetting (1..8) */
	uint16_t max_packet_size;	/* Effective bytes/microframe */
};

enum wci720p_buf_state {
	WCI720P_BUF_IDLE = 0,
	WCI720P_BUF_QUEUED,
	WCI720P_BUF_ACTIVE,
	WCI720P_BUF_DONE,
};

/*
 * Reference-counted backing memory for a single V4L2 frame buffer.
 * Shared safely between the driver and userland VM objects created by
 * d_mmap_single() so physical pages are NEVER freed while mapped.
 */
struct wci720p_buf_mem {
	volatile u_int	 refcnt;
	void		*vaddr;		/* contigmalloc() virtual address */
	size_t		 alloc_size;	/* Page-aligned allocated size */
};

struct wci720p_buffer {
	uint32_t index;
	enum wci720p_buf_state state;
	struct wci720p_buf_mem *mem;
	uint32_t mmap_offset;		/* Byte offset for V4L2 mmap() */
	uint32_t bytesused;
	uint32_t sequence;
	uint32_t flags;
	struct timeval timestamp;
	TAILQ_ENTRY(wci720p_buffer) entry;
};

struct wci720p_softc;

/* Per-open file descriptor context (via devfs_set_cdevpriv) */
struct wci720p_client {
	struct wci720p_softc *sc;	/* Cleared on device detach */
	TAILQ_ENTRY(wci720p_client) entry;
};

struct wci720p_ctrl_desc {
	uint32_t v4l2_id;
	uint32_t v4l2_type;
	const char *name;
	uint8_t  entity;
	uint8_t  selector;
	uint8_t  size;			/* UVC control size in bytes (1, 2, or 4) */
	uint8_t  is_signed;
};

struct wci720p_softc {
	device_t		 sc_dev;
	struct usb_device	*sc_udev;
	struct cdev		*sc_cdev;

	struct sx		 sc_sx;		/* Sleepable control-path lock */
	struct mtx		 sc_mtx;	/* Fast USB callback / queue lock */
	struct cv		 sc_cv;
	struct selinfo		 sc_selinfo;

	uint8_t			 sc_vc_iface_index;
	uint8_t			 sc_vs_iface_index;
	uint8_t			 sc_detached;
	uint8_t			 sc_streaming;
	uint8_t			 sc_read_streaming;

	/* Client tracking & exclusive streaming ownership */
	struct wci720p_client	*sc_owner;
	TAILQ_HEAD(, wci720p_client) sc_clients;

	/* Error log rate limiting */
	struct timeval		 sc_err_last;
	int			 sc_err_cur;

	/* Current selected video format */
	const struct wci720p_format_desc *sc_cur_fmt;
	const struct wci720p_frame_desc  *sc_cur_frame;
	uint32_t		 sc_cur_interval;	/* 100 ns units */

	/* Active UVC streaming state */
	struct uvc_streaming_control sc_ctrl;
	uint8_t			 sc_cur_alt;
	uint16_t		 sc_max_pkt_size;
	struct usb_xfer		*sc_xfer[WCI720P_ISOC_XFERS];

	/* Frame reassembly state */
	uint8_t			 sc_last_fid;
	uint8_t			 sc_fid_valid;
	uint8_t			 sc_drop_frame;
	uint32_t		 sc_sequence;

	/* V4L2 buffer pool */
	struct wci720p_buffer	 sc_bufs[WCI720P_MAX_BUFFERS];
	uint32_t		 sc_num_bufs;
	struct wci720p_buffer	*sc_active_buf;
	TAILQ_HEAD(, wci720p_buffer) sc_queued;
	TAILQ_HEAD(, wci720p_buffer) sc_done;
};

MALLOC_DECLARE(M_WCI720P);

/* Global hardware tables (defined in wci720p_uvc.c) */
extern const struct wci720p_format_desc wci720p_formats[WCI720P_NUM_FORMATS];
extern const struct wci720p_ctrl_desc wci720p_controls[];
extern const size_t wci720p_num_controls;

/* Global mutex protecting client->sc invalidation on detach */
extern struct mtx wci720p_client_mtx;

/* UVC engine functions (wci720p_uvc.c) */
int  wci720p_uvc_init_defaults(struct wci720p_softc *sc);
int  wci720p_uvc_start_streaming(struct wci720p_softc *sc);
void wci720p_uvc_stop_streaming(struct wci720p_softc *sc);
int  wci720p_uvc_ctrl_query(struct wci720p_softc *sc,
	const struct wci720p_ctrl_desc *cd, uint8_t req, int32_t *val);
int  wci720p_uvc_ctrl_set(struct wci720p_softc *sc,
	const struct wci720p_ctrl_desc *cd, int32_t val);

/* V4L2 character device functions (wci720p_v4l2.c) */
int  wci720p_v4l2_attach(struct wci720p_softc *sc);
void wci720p_v4l2_detach(struct wci720p_softc *sc);
void wci720p_detach_clients(struct wci720p_softc *sc);
void wci720p_free_buffers(struct wci720p_softc *sc);
int  wci720p_alloc_buffers(struct wci720p_softc *sc, uint32_t count);

#endif /* _WCI720P_H_ */
