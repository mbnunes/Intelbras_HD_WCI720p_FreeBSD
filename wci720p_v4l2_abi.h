/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * V4L2 userland ABI definitions for FreeBSD/GhostBSD native kernel drivers.
 * Layout and ioctl encodings match multimedia/v4l_compat (linux/videodev2.h)
 * on 64-bit FreeBSD (amd64/arm64).
 */

#ifndef _WCI720P_V4L2_ABI_H_
#define _WCI720P_V4L2_ABI_H_

#include <sys/types.h>
#include <sys/ioccom.h>
#include <sys/time.h>

/* Four-character-code (FOURCC) */
#define v4l2_fourcc(a, b, c, d) \
	((uint32_t)(a) | ((uint32_t)(b) << 8) | \
	 ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))

/* Pixel formats supported by Intelbras HD WCI720p */
#define V4L2_PIX_FMT_YUYV	v4l2_fourcc('Y', 'U', 'Y', 'V')
#define V4L2_PIX_FMT_MJPEG	v4l2_fourcc('M', 'J', 'P', 'G')
#define V4L2_PIX_FMT_H264	v4l2_fourcc('H', '2', '6', '4')

/* Buffer types */
#define V4L2_BUF_TYPE_VIDEO_CAPTURE	1

/* Memory types */
#define V4L2_MEMORY_MMAP		1

/* Field orders */
#define V4L2_FIELD_ANY			0
#define V4L2_FIELD_NONE			1

/* Colorspaces */
#define V4L2_COLORSPACE_SRGB		8

/* Capabilities */
#define V4L2_CAP_VIDEO_CAPTURE		0x00000001
#define V4L2_CAP_READWRITE		0x01000000
#define V4L2_CAP_STREAMING		0x04000000
#define V4L2_CAP_DEVICE_CAPS		0x80000000

/* Format flags */
#define V4L2_FMT_FLAG_COMPRESSED	0x0001

/* Frame size & interval types */
#define V4L2_FRMSIZE_TYPE_DISCRETE	1
#define V4L2_FRMIVAL_TYPE_DISCRETE	1

/* Buffer flags */
#define V4L2_BUF_FLAG_MAPPED		0x00000001
#define V4L2_BUF_FLAG_QUEUED		0x00000002
#define V4L2_BUF_FLAG_DONE		0x00000004
#define V4L2_BUF_FLAG_ERROR		0x00000040
#define V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC 0x00002000

/* Input types */
#define V4L2_INPUT_TYPE_CAMERA		2

/* Capture parm capabilities */
#define V4L2_CAP_TIMEPERFRAME		0x1000

/* Control classes and standard IDs */
#define V4L2_CTRL_CLASS_USER		0x00980000
#define V4L2_CID_BASE			(V4L2_CTRL_CLASS_USER | 0x900)
#define V4L2_CID_BRIGHTNESS		(V4L2_CID_BASE + 0)
#define V4L2_CID_CONTRAST		(V4L2_CID_BASE + 1)
#define V4L2_CID_SATURATION		(V4L2_CID_BASE + 2)
#define V4L2_CID_AUTO_WHITE_BALANCE	(V4L2_CID_BASE + 12)
#define V4L2_CID_GAIN			(V4L2_CID_BASE + 19)
#define V4L2_CID_POWER_LINE_FREQUENCY	(V4L2_CID_BASE + 24)
#define V4L2_CID_WHITE_BALANCE_TEMPERATURE (V4L2_CID_BASE + 26)
#define V4L2_CID_SHARPNESS		(V4L2_CID_BASE + 27)

#define V4L2_CTRL_CLASS_CAMERA		0x009a0000
#define V4L2_CID_CAMERA_CLASS_BASE	(V4L2_CTRL_CLASS_CAMERA | 0x900)
#define V4L2_CID_EXPOSURE_AUTO		(V4L2_CID_CAMERA_CLASS_BASE + 1)
#define V4L2_CID_EXPOSURE_ABSOLUTE	(V4L2_CID_CAMERA_CLASS_BASE + 2)

#define V4L2_CTRL_FLAG_NEXT_CTRL	0x80000000

/* Control types */
#define V4L2_CTRL_TYPE_INTEGER		1
#define V4L2_CTRL_TYPE_BOOLEAN		2
#define V4L2_CTRL_TYPE_MENU		3

/* Exposure auto values */
#define V4L2_EXPOSURE_AUTO		0
#define V4L2_EXPOSURE_MANUAL		1
#define V4L2_EXPOSURE_SHUTTER_PRIORITY	2
#define V4L2_EXPOSURE_APERTURE_PRIORITY	3

struct v4l2_fract {
	uint32_t numerator;
	uint32_t denominator;
};

struct v4l2_capability {
	uint8_t  driver[16];
	uint8_t  card[32];
	uint8_t  bus_info[32];
	uint32_t version;
	uint32_t capabilities;
	uint32_t device_caps;
	uint32_t reserved[3];
};

struct v4l2_pix_format {
	uint32_t width;
	uint32_t height;
	uint32_t pixelformat;
	uint32_t field;
	uint32_t bytesperline;
	uint32_t sizeimage;
	uint32_t colorspace;
	uint32_t priv;
	uint32_t flags;
	uint32_t ycbcr_enc;
	uint32_t quantization;
	uint32_t xfer_func;
};

struct v4l2_format {
	uint32_t type;
	union {
		struct v4l2_pix_format pix;
		uint8_t raw_data[200];
	} fmt;
};

struct v4l2_fmtdesc {
	uint32_t index;
	uint32_t type;
	uint32_t flags;
	uint8_t  description[32];
	uint32_t pixelformat;
	uint32_t mbus_code;
	uint32_t reserved[3];
};

struct v4l2_frmsize_discrete {
	uint32_t width;
	uint32_t height;
};

struct v4l2_frmsize_stepwise {
	uint32_t min_width;
	uint32_t max_width;
	uint32_t step_width;
	uint32_t min_height;
	uint32_t max_height;
	uint32_t step_height;
};

struct v4l2_frmsizeenum {
	uint32_t index;
	uint32_t pixel_format;
	uint32_t type;
	union {
		struct v4l2_frmsize_discrete discrete;
		struct v4l2_frmsize_stepwise stepwise;
	};
	uint32_t reserved[2];
};

struct v4l2_frmival_stepwise {
	struct v4l2_fract min;
	struct v4l2_fract max;
	struct v4l2_fract step;
};

struct v4l2_frmivalenum {
	uint32_t index;
	uint32_t pixel_format;
	uint32_t width;
	uint32_t height;
	uint32_t type;
	union {
		struct v4l2_fract discrete;
		struct v4l2_frmival_stepwise stepwise;
	};
	uint32_t reserved[2];
};

struct v4l2_requestbuffers {
	uint32_t count;
	uint32_t type;
	uint32_t memory;
	uint32_t capabilities;
	uint8_t  flags;
	uint8_t  reserved[3];
};

struct v4l2_timecode {
	uint32_t type;
	uint32_t flags;
	uint8_t  frames;
	uint8_t  seconds;
	uint8_t  minutes;
	uint8_t  hours;
	uint8_t  userbits[4];
};

struct v4l2_buffer {
	uint32_t index;
	uint32_t type;
	uint32_t bytesused;
	uint32_t flags;
	uint32_t field;
	struct timeval timestamp;
	struct v4l2_timecode timecode;
	uint32_t sequence;
	uint32_t memory;
	union {
		uint32_t offset;
		unsigned long userptr;
		void *planes;
		int32_t fd;
	} m;
	uint32_t length;
	uint32_t reserved2;
	union {
		int32_t request_fd;
		uint32_t reserved;
	};
};

struct v4l2_captureparm {
	uint32_t capability;
	uint32_t capturemode;
	struct v4l2_fract timeperframe;
	uint32_t extendedmode;
	uint32_t readbuffers;
	uint32_t reserved[4];
};

struct v4l2_streamparm {
	uint32_t type;
	union {
		struct v4l2_captureparm capture;
		uint8_t raw_data[200];
	} parm;
};

struct v4l2_input {
	uint32_t index;
	uint8_t  name[32];
	uint32_t type;
	uint32_t audioset;
	uint32_t tuner;
	uint64_t std;
	uint32_t status;
	uint32_t capabilities;
	uint32_t reserved[3];
};

struct v4l2_control {
	uint32_t id;
	int32_t  value;
};

struct v4l2_queryctrl {
	uint32_t id;
	uint32_t type;
	uint8_t  name[32];
	int32_t  minimum;
	int32_t  maximum;
	int32_t  step;
	int32_t  default_value;
	uint32_t flags;
	uint32_t reserved[2];
};

/* V4L2 IOCTL commands (FreeBSD sys/ioccom.h encoding, matching v4l_compat) */
#define VIDIOC_QUERYCAP		_IOR('V',  0, struct v4l2_capability)
#define VIDIOC_ENUM_FMT		_IOWR('V', 2, struct v4l2_fmtdesc)
#define VIDIOC_G_FMT		_IOWR('V', 4, struct v4l2_format)
#define VIDIOC_S_FMT		_IOWR('V', 5, struct v4l2_format)
#define VIDIOC_REQBUFS		_IOWR('V', 8, struct v4l2_requestbuffers)
#define VIDIOC_QUERYBUF		_IOWR('V', 9, struct v4l2_buffer)
#define VIDIOC_QBUF		_IOWR('V', 15, struct v4l2_buffer)
#define VIDIOC_DQBUF		_IOWR('V', 17, struct v4l2_buffer)
#define VIDIOC_STREAMON		_IOW('V',  18, int)
#define VIDIOC_STREAMOFF	_IOW('V',  19, int)
#define VIDIOC_G_PARM		_IOWR('V', 21, struct v4l2_streamparm)
#define VIDIOC_S_PARM		_IOWR('V', 22, struct v4l2_streamparm)
#define VIDIOC_ENUMINPUT	_IOWR('V', 26, struct v4l2_input)
#define VIDIOC_G_CTRL		_IOWR('V', 27, struct v4l2_control)
#define VIDIOC_S_CTRL		_IOWR('V', 28, struct v4l2_control)
#define VIDIOC_QUERYCTRL	_IOWR('V', 36, struct v4l2_queryctrl)
#define VIDIOC_G_INPUT		_IOR('V',  38, int)
#define VIDIOC_S_INPUT		_IOWR('V', 39, int)
#define VIDIOC_TRY_FMT		_IOWR('V', 64, struct v4l2_format)
#define VIDIOC_ENUM_FRAMESIZES	_IOWR('V', 74, struct v4l2_frmsizeenum)
#define VIDIOC_ENUM_FRAMEINTERVALS _IOWR('V', 75, struct v4l2_frmivalenum)

#endif /* _WCI720P_V4L2_ABI_H_ */
