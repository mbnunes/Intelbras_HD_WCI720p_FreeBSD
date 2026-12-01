/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Hardened native FreeBSD/GhostBSD V4L2 character device (/dev/videoN)
 * for Intelbras HD WCI720p (1d6c:0103).
 *
 * Security hardening:
 *  - Reference-counted buffer backing memory (wci720p_buf_mem) paired with
 *    d_mmap_single() / cdev_pager_allocate() so physical pages are NEVER
 *    returned to contigfree() while mapped by userland.
 *  - W^X enforcement (rejects VM_PROT_EXECUTE) and strict offset/size checks.
 *  - Sleepable sx(9) lock serializing all control-path operations.
 *  - Per-open devfs_set_cdevpriv() client tracking with exclusive streaming
 *    ownership and safe hot-unplug invalidation.
 *  - Restrictive default device node permissions (root:wheel 0600).
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/conf.h>
#include <sys/fcntl.h>
#include <sys/malloc.h>
#include <sys/poll.h>
#include <sys/proc.h>
#include <sys/uio.h>
#include <vm/vm.h>
#include <vm/pmap.h>
#include <vm/vm_object.h>
#include <vm/vm_page.h>
#include <vm/vm_pager.h>

#include "wci720p.h"

static d_open_t		wci720p_open;
static d_read_t		wci720p_read;
static d_ioctl_t	wci720p_ioctl;
static d_poll_t		wci720p_poll;
static d_mmap_single_t	wci720p_mmap_single;

static struct cdevsw wci720p_cdevsw = {
	.d_version     = D_VERSION,
	.d_open        = wci720p_open,
	.d_read        = wci720p_read,
	.d_ioctl       = wci720p_ioctl,
	.d_poll        = wci720p_poll,
	.d_mmap_single = wci720p_mmap_single,
	.d_name        = "wci720p",
};

/* ---------- Reference-counted buffer memory & cdev pager ---------- */

static void
wci720p_buf_mem_release(struct wci720p_buf_mem *mem)
{
	if (mem == NULL)
		return;
	if (refcount_release(&mem->refcnt)) {
		if (mem->vaddr != NULL)
			contigfree(mem->vaddr, mem->alloc_size, M_WCI720P);
		free(mem, M_WCI720P);
	}
}

static int
wci720p_pager_ctor(void *handle, vm_ooffset_t size, vm_prot_t prot,
    vm_ooffset_t foff, struct ucred *cred, u_short *color)
{
	struct wci720p_buf_mem *mem = handle;

	if (mem == NULL || mem->vaddr == NULL)
		return (EINVAL);
	if (prot & VM_PROT_EXECUTE)
		return (EACCES);
	if (foff < 0 || size == 0 || (uint64_t)foff >= mem->alloc_size ||
	    (uint64_t)size > mem->alloc_size - (uint64_t)foff)
		return (EINVAL);

	/* Acquire a reference owned by this VM object */
	refcount_acquire(&mem->refcnt);
	*color = 0;
	return (0);
}

static void
wci720p_pager_dtor(void *handle)
{
	struct wci720p_buf_mem *mem = handle;

	wci720p_buf_mem_release(mem);
}

static int
wci720p_pager_fault(vm_object_t object, vm_ooffset_t offset, int prot,
    vm_page_t *mres)
{
	struct wci720p_buf_mem *mem = object->handle;
	vm_paddr_t paddr;
	vm_page_t m, oldm;
	vm_pindex_t pindex;

	if (mem == NULL || mem->vaddr == NULL)
		return (VM_PAGER_ERROR);
	if (offset < 0 || (uint64_t)offset >= mem->alloc_size)
		return (VM_PAGER_ERROR);

	paddr = pmap_kextract((vm_offset_t)mem->vaddr + (vm_offset_t)offset);
	oldm = *mres;
	if ((oldm->flags & PG_FICTITIOUS) != 0) {
		m = oldm;
		vm_page_updatefake(m, paddr, object->memattr);
	} else {
		pindex = oldm->pindex;
		VM_OBJECT_WUNLOCK(object);
		m = vm_page_getfake(paddr, object->memattr);
		VM_OBJECT_WLOCK(object);
		vm_page_replace(m, object, pindex, oldm);
		*mres = m;
	}
	m->valid = VM_PAGE_BITS_ALL;
	return (VM_PAGER_OK);
}

static const struct cdev_pager_ops wci720p_pager_ops = {
	.cdev_pg_ctor  = wci720p_pager_ctor,
	.cdev_pg_dtor  = wci720p_pager_dtor,
	.cdev_pg_fault = wci720p_pager_fault,
};

/* ---------- Format / control lookup helpers ---------- */

static const struct wci720p_format_desc *
wci720p_find_format(uint32_t pixfmt)
{
	int i;

	for (i = 0; i < WCI720P_NUM_FORMATS; i++) {
		if (wci720p_formats[i].pixelformat == pixfmt)
			return (&wci720p_formats[i]);
	}
	return (&wci720p_formats[0]);
}

static const struct wci720p_frame_desc *
wci720p_find_closest_frame(const struct wci720p_format_desc *fmt,
    uint32_t width, uint32_t height)
{
	const struct wci720p_frame_desc *best = &fmt->frames[0];
	uint64_t best_diff = UINT64_MAX;
	int i;

	for (i = 0; i < fmt->num_frames; i++) {
		int64_t dw = (int64_t)fmt->frames[i].width - (int64_t)width;
		int64_t dh = (int64_t)fmt->frames[i].height - (int64_t)height;
		uint64_t diff = (uint64_t)(dw * dw + dh * dh);

		if (diff < best_diff) {
			best_diff = diff;
			best = &fmt->frames[i];
		}
	}
	return (best);
}

static const struct wci720p_ctrl_desc *
wci720p_find_ctrl(uint32_t id)
{
	size_t i;

	if (id & V4L2_CTRL_FLAG_NEXT_CTRL) {
		uint32_t base = id & ~V4L2_CTRL_FLAG_NEXT_CTRL;
		const struct wci720p_ctrl_desc *next = NULL;

		for (i = 0; i < wci720p_num_controls; i++) {
			if (wci720p_controls[i].v4l2_id > base) {
				if (next == NULL ||
				    wci720p_controls[i].v4l2_id < next->v4l2_id)
					next = &wci720p_controls[i];
			}
		}
		return (next);
	}

	for (i = 0; i < wci720p_num_controls; i++) {
		if (wci720p_controls[i].v4l2_id == id)
			return (&wci720p_controls[i]);
	}
	return (NULL);
}

/* ---------- Buffer pool management (caller must hold sc->sc_sx) ---------- */

static int
wci720p_buffers_mapped(struct wci720p_softc *sc)
{
	uint32_t i;

	for (i = 0; i < sc->sc_num_bufs; i++) {
		if (sc->sc_bufs[i].mem != NULL &&
		    refcount_load(&sc->sc_bufs[i].mem->refcnt) > 1)
			return (1);
	}
	return (0);
}

void
wci720p_free_buffers(struct wci720p_softc *sc)
{
	uint32_t i;

	sx_assert(&sc->sc_sx, SA_XLOCKED);

	mtx_lock(&sc->sc_mtx);
	sc->sc_active_buf = NULL;
	TAILQ_INIT(&sc->sc_queued);
	TAILQ_INIT(&sc->sc_done);
	mtx_unlock(&sc->sc_mtx);

	for (i = 0; i < sc->sc_num_bufs; i++) {
		wci720p_buf_mem_release(sc->sc_bufs[i].mem);
		sc->sc_bufs[i].mem = NULL;
		sc->sc_bufs[i].state = WCI720P_BUF_IDLE;
		sc->sc_bufs[i].bytesused = 0;
		sc->sc_bufs[i].flags = 0;
	}
	sc->sc_num_bufs = 0;
}

int
wci720p_alloc_buffers(struct wci720p_softc *sc, uint32_t count)
{
	size_t frame_sz, alloc_sz;
	uint32_t i, offset = 0;

	sx_assert(&sc->sc_sx, SA_XLOCKED);

	/* Refuse reallocation while userland still has mmap() references */
	if (wci720p_buffers_mapped(sc))
		return (EBUSY);

	wci720p_free_buffers(sc);

	if (count == 0)
		return (0);
	if (count > WCI720P_MAX_BUFFERS)
		count = WCI720P_MAX_BUFFERS;

	frame_sz = sc->sc_cur_frame->max_frame_size;
	if (frame_sz == 0 || frame_sz > WCI720P_MAX_FRAME_SIZE)
		frame_sz = WCI720P_MAX_FRAME_SIZE;
	alloc_sz = roundup(frame_sz, PAGE_SIZE);

	for (i = 0; i < count; i++) {
		struct wci720p_buf_mem *mem;
		void *vaddr;

		mem = malloc(sizeof(*mem), M_WCI720P, M_WAITOK | M_ZERO);
		vaddr = contigmalloc(alloc_sz, M_WCI720P,
		    M_WAITOK | M_ZERO, 0, ~0UL, PAGE_SIZE, 0);
		if (vaddr == NULL) {
			free(mem, M_WCI720P);
			sc->sc_num_bufs = i;
			wci720p_free_buffers(sc);
			return (ENOMEM);
		}
		refcount_init(&mem->refcnt, 1);
		mem->vaddr = vaddr;
		mem->alloc_size = alloc_sz;

		sc->sc_bufs[i].index = i;
		sc->sc_bufs[i].state = WCI720P_BUF_IDLE;
		sc->sc_bufs[i].mem = mem;
		sc->sc_bufs[i].mmap_offset = offset;
		sc->sc_bufs[i].bytesused = 0;
		sc->sc_bufs[i].flags = 0;
		offset += (uint32_t)alloc_sz;
	}
	sc->sc_num_bufs = count;
	return (0);
}

static void
wci720p_fill_pix_format(struct v4l2_pix_format *pix,
    const struct wci720p_format_desc *fmt,
    const struct wci720p_frame_desc *frm)
{
	memset(pix, 0, sizeof(*pix));
	pix->width = frm->width;
	pix->height = frm->height;
	pix->pixelformat = fmt->pixelformat;
	pix->field = V4L2_FIELD_NONE;
	pix->bytesperline = (fmt->bpp > 0) ? (frm->width * fmt->bpp / 8) : 0;
	pix->sizeimage = frm->max_frame_size;
	pix->colorspace = V4L2_COLORSPACE_SRGB;
}

static void
wci720p_fill_v4l2_buf(struct v4l2_buffer *vb, const struct wci720p_buffer *buf)
{
	memset(vb, 0, sizeof(*vb));
	vb->index = buf->index;
	vb->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	vb->bytesused = buf->bytesused;
	vb->flags = buf->flags;
	if (buf->mem != NULL && refcount_load(&buf->mem->refcnt) > 1)
		vb->flags |= V4L2_BUF_FLAG_MAPPED;
	vb->field = V4L2_FIELD_NONE;
	vb->timestamp = buf->timestamp;
	vb->sequence = buf->sequence;
	vb->memory = V4L2_MEMORY_MMAP;
	vb->m.offset = buf->mmap_offset;
	vb->length = (buf->mem != NULL) ? (uint32_t)buf->mem->alloc_size : 0;
}

/* ---------- Per-open client lifecycle & exclusive ownership ---------- */

static int
wci720p_claim_owner(struct wci720p_softc *sc, struct wci720p_client *cl)
{
	sx_assert(&sc->sc_sx, SA_XLOCKED);

	if (sc->sc_owner == NULL)
		sc->sc_owner = cl;
	if (sc->sc_owner != cl)
		return (EBUSY);
	return (0);
}

static void
wci720p_client_dtor(void *arg)
{
	struct wci720p_client *cl = arg;
	struct wci720p_softc *sc;

	mtx_lock(&wci720p_client_mtx);
	sc = cl->sc;
	if (sc != NULL) {
		TAILQ_REMOVE(&sc->sc_clients, cl, entry);
		cl->sc = NULL;
	}
	mtx_unlock(&wci720p_client_mtx);

	if (sc != NULL) {
		sx_xlock(&sc->sc_sx);
		if (sc->sc_owner == cl) {
			wci720p_uvc_stop_streaming(sc);
			sc->sc_read_streaming = 0;
			wci720p_free_buffers(sc);
			sc->sc_owner = NULL;
		}
		sx_xunlock(&sc->sc_sx);
	}

	free(cl, M_WCI720P);
}

void
wci720p_detach_clients(struct wci720p_softc *sc)
{
	struct wci720p_client *cl;

	mtx_lock(&wci720p_client_mtx);
	while ((cl = TAILQ_FIRST(&sc->sc_clients)) != NULL) {
		TAILQ_REMOVE(&sc->sc_clients, cl, entry);
		cl->sc = NULL;
	}
	mtx_unlock(&wci720p_client_mtx);
}

static int
wci720p_open(struct cdev *dev, int oflags, int devtype, struct thread *td)
{
	struct wci720p_softc *sc = dev->si_drv1;
	struct wci720p_client *cl;
	int err;

	if (sc == NULL)
		return (ENXIO);

	sx_xlock(&sc->sc_sx);
	if (sc->sc_detached) {
		sx_xunlock(&sc->sc_sx);
		return (ENXIO);
	}

	cl = malloc(sizeof(*cl), M_WCI720P, M_WAITOK | M_ZERO);
	cl->sc = sc;

	mtx_lock(&wci720p_client_mtx);
	TAILQ_INSERT_TAIL(&sc->sc_clients, cl, entry);
	mtx_unlock(&wci720p_client_mtx);

	err = devfs_set_cdevpriv(cl, wci720p_client_dtor);
	if (err != 0) {
		mtx_lock(&wci720p_client_mtx);
		TAILQ_REMOVE(&sc->sc_clients, cl, entry);
		cl->sc = NULL;
		mtx_unlock(&wci720p_client_mtx);
		free(cl, M_WCI720P);
	}
	sx_xunlock(&sc->sc_sx);
	return (err);
}

static int
wci720p_read(struct cdev *dev, struct uio *uio, int ioflag)
{
	struct wci720p_softc *sc = dev->si_drv1;
	struct wci720p_client *cl;
	struct wci720p_buffer *buf;
	struct wci720p_buf_mem *mem;
	size_t to_copy;
	int err, i;

	if (sc == NULL)
		return (ENXIO);
	if (devfs_get_cdevpriv((void **)&cl) != 0 || cl == NULL)
		return (ENXIO);

	sx_xlock(&sc->sc_sx);
	if (sc->sc_detached) {
		sx_xunlock(&sc->sc_sx);
		return (ENXIO);
	}
	err = wci720p_claim_owner(sc, cl);
	if (err != 0) {
		sx_xunlock(&sc->sc_sx);
		return (err);
	}

	/* Auto-start streaming for simple read() consumers */
	if (!sc->sc_streaming) {
		if (sc->sc_num_bufs == 0) {
			err = wci720p_alloc_buffers(sc, WCI720P_DEFAULT_BUFFERS);
			if (err != 0) {
				sx_xunlock(&sc->sc_sx);
				return (err);
			}
		}
		mtx_lock(&sc->sc_mtx);
		for (i = 0; i < (int)sc->sc_num_bufs; i++) {
			if (sc->sc_bufs[i].state == WCI720P_BUF_IDLE) {
				sc->sc_bufs[i].state = WCI720P_BUF_QUEUED;
				sc->sc_bufs[i].flags = V4L2_BUF_FLAG_QUEUED;
				TAILQ_INSERT_TAIL(&sc->sc_queued,
				    &sc->sc_bufs[i], entry);
			}
		}
		mtx_unlock(&sc->sc_mtx);

		err = wci720p_uvc_start_streaming(sc);
		if (err != 0) {
			sx_xunlock(&sc->sc_sx);
			return (err);
		}
		sc->sc_read_streaming = 1;
	}
	sx_xunlock(&sc->sc_sx);

	mtx_lock(&sc->sc_mtx);
	while (TAILQ_EMPTY(&sc->sc_done)) {
		if (sc->sc_detached) {
			mtx_unlock(&sc->sc_mtx);
			return (ENXIO);
		}
		if (!sc->sc_streaming) {
			mtx_unlock(&sc->sc_mtx);
			return (EINVAL);
		}
		if (ioflag & IO_NDELAY) {
			mtx_unlock(&sc->sc_mtx);
			return (EAGAIN);
		}
		err = cv_wait_sig(&sc->sc_cv, &sc->sc_mtx);
		if (err != 0) {
			mtx_unlock(&sc->sc_mtx);
			return (err);
		}
	}

	buf = TAILQ_FIRST(&sc->sc_done);
	TAILQ_REMOVE(&sc->sc_done, buf, entry);
	buf->state = WCI720P_BUF_IDLE;
	mem = buf->mem;
	to_copy = min(uio->uio_resid, (size_t)buf->bytesused);
	if (mem != NULL)
		refcount_acquire(&mem->refcnt);
	mtx_unlock(&sc->sc_mtx);

	if (mem == NULL || mem->vaddr == NULL) {
		wci720p_buf_mem_release(mem);
		return (EIO);
	}

	if (to_copy > mem->alloc_size)
		to_copy = mem->alloc_size;
	err = uiomove(mem->vaddr, (int)to_copy, uio);
	wci720p_buf_mem_release(mem);

	/* Re-queue buffer for continuous read() streaming */
	mtx_lock(&sc->sc_mtx);
	if (sc->sc_streaming && !sc->sc_detached && buf->mem != NULL) {
		buf->bytesused = 0;
		buf->state = WCI720P_BUF_QUEUED;
		buf->flags = V4L2_BUF_FLAG_QUEUED;
		TAILQ_INSERT_TAIL(&sc->sc_queued, buf, entry);
	}
	mtx_unlock(&sc->sc_mtx);

	return (err);
}

static int
wci720p_poll(struct cdev *dev, int events, struct thread *td)
{
	struct wci720p_softc *sc = dev->si_drv1;
	int revents = 0;

	if (sc == NULL)
		return (POLLERR);

	mtx_lock(&sc->sc_mtx);
	if (sc->sc_detached) {
		revents = POLLHUP | POLLERR;
	} else if (events & (POLLIN | POLLRDNORM)) {
		if (!TAILQ_EMPTY(&sc->sc_done))
			revents |= events & (POLLIN | POLLRDNORM);
		else
			selrecord(td, &sc->sc_selinfo);
	}
	mtx_unlock(&sc->sc_mtx);
	return (revents);
}

static int
wci720p_mmap_single(struct cdev *dev, vm_ooffset_t *offset, vm_size_t size,
    struct vm_object **object, int nprot)
{
	struct wci720p_softc *sc = dev->si_drv1;
	struct wci720p_client *cl;
	struct wci720p_buf_mem *mem = NULL;
	vm_ooffset_t rel = 0;
	uint32_t i;
	int err = EINVAL;

	if (sc == NULL)
		return (ENXIO);
	if (devfs_get_cdevpriv((void **)&cl) != 0 || cl == NULL)
		return (ENXIO);

	/* Enforce W^X and strict page alignment */
	if (nprot & VM_PROT_EXECUTE)
		return (EACCES);
	if (*offset < 0 || (*offset & PAGE_MASK) != 0 ||
	    size == 0 || (size & PAGE_MASK) != 0)
		return (EINVAL);

	sx_xlock(&sc->sc_sx);
	if (sc->sc_detached) {
		err = ENXIO;
		goto out;
	}
	if (sc->sc_owner != cl) {
		err = EBUSY;
		goto out;
	}

	for (i = 0; i < sc->sc_num_bufs; i++) {
		struct wci720p_buffer *buf = &sc->sc_bufs[i];

		if (buf->mem == NULL)
			continue;
		if ((uint64_t)*offset >= buf->mmap_offset &&
		    (uint64_t)*offset < buf->mmap_offset + buf->mem->alloc_size) {
			rel = *offset - buf->mmap_offset;
			/* Mapping must stay strictly within this single buffer */
			if ((uint64_t)size > buf->mem->alloc_size - (uint64_t)rel) {
				err = EINVAL;
				goto out;
			}
			mem = buf->mem;
			refcount_acquire(&mem->refcnt);
			break;
		}
	}

	if (mem == NULL) {
		err = EINVAL;
		goto out;
	}
	sx_xunlock(&sc->sc_sx);

	*object = cdev_pager_allocate(mem, OBJT_DEVICE, &wci720p_pager_ops,
	    size, nprot, rel, curthread->td_ucred);
	/* Drop our temporary reference; pager ctor took its own on success */
	wci720p_buf_mem_release(mem);

	if (*object == NULL)
		return (ENOMEM);

	*offset = rel;
	return (0);

out:
	sx_xunlock(&sc->sc_sx);
	return (err);
}

static int
wci720p_ioctl(struct cdev *dev, u_long cmd, caddr_t data, int fflag,
    struct thread *td)
{
	struct wci720p_softc *sc = dev->si_drv1;
	struct wci720p_client *cl;
	int err = 0;

	if (sc == NULL)
		return (ENXIO);
	if (devfs_get_cdevpriv((void **)&cl) != 0 || cl == NULL)
		return (ENXIO);

	/*
	 * VIDIOC_DQBUF may block waiting for a frame; handle ownership check
	 * under sc_sx, then wait under sc_mtx without holding sc_sx so
	 * STREAMOFF / detach never deadlock.
	 */
	if (cmd == VIDIOC_DQBUF) {
		struct v4l2_buffer *vb = (struct v4l2_buffer *)data;
		struct wci720p_buffer *buf;

		if (vb->type != V4L2_BUF_TYPE_VIDEO_CAPTURE ||
		    vb->memory != V4L2_MEMORY_MMAP)
			return (EINVAL);

		sx_xlock(&sc->sc_sx);
		if (sc->sc_detached) {
			sx_xunlock(&sc->sc_sx);
			return (ENXIO);
		}
		if (sc->sc_owner != cl) {
			sx_xunlock(&sc->sc_sx);
			return (EBUSY);
		}
		sx_xunlock(&sc->sc_sx);

		mtx_lock(&sc->sc_mtx);
		while (TAILQ_EMPTY(&sc->sc_done)) {
			if (sc->sc_detached) {
				mtx_unlock(&sc->sc_mtx);
				return (ENXIO);
			}
			if (!sc->sc_streaming) {
				mtx_unlock(&sc->sc_mtx);
				return (EINVAL);
			}
			if (fflag & O_NONBLOCK) {
				mtx_unlock(&sc->sc_mtx);
				return (EAGAIN);
			}
			err = cv_wait_sig(&sc->sc_cv, &sc->sc_mtx);
			if (err != 0) {
				mtx_unlock(&sc->sc_mtx);
				return (err);
			}
		}

		buf = TAILQ_FIRST(&sc->sc_done);
		TAILQ_REMOVE(&sc->sc_done, buf, entry);
		buf->state = WCI720P_BUF_IDLE;
		buf->flags &= ~(V4L2_BUF_FLAG_QUEUED | V4L2_BUF_FLAG_DONE);
		wci720p_fill_v4l2_buf(vb, buf);
		mtx_unlock(&sc->sc_mtx);
		return (0);
	}

	sx_xlock(&sc->sc_sx);
	if (sc->sc_detached) {
		sx_xunlock(&sc->sc_sx);
		return (ENXIO);
	}

	switch (cmd) {
	case VIDIOC_QUERYCAP: {
		struct v4l2_capability *cap = (struct v4l2_capability *)data;

		memset(cap, 0, sizeof(*cap));
		strlcpy((char *)cap->driver, "wci720p", sizeof(cap->driver));
		strlcpy((char *)cap->card, "Intelbras HD WCI720p",
		    sizeof(cap->card));
		snprintf((char *)cap->bus_info, sizeof(cap->bus_info),
		    "usb-%s", device_get_nameunit(sc->sc_dev));
		cap->version = (1 << 16) | (0 << 8) | 0;
		cap->device_caps = V4L2_CAP_VIDEO_CAPTURE |
		    V4L2_CAP_STREAMING | V4L2_CAP_READWRITE;
		cap->capabilities = cap->device_caps | V4L2_CAP_DEVICE_CAPS;
		break;
	}

	case VIDIOC_ENUMINPUT: {
		struct v4l2_input *inp = (struct v4l2_input *)data;

		if (inp->index != 0) {
			err = EINVAL;
			break;
		}
		memset(inp, 0, sizeof(*inp));
		inp->index = 0;
		strlcpy((char *)inp->name, "Camera 1", sizeof(inp->name));
		inp->type = V4L2_INPUT_TYPE_CAMERA;
		break;
	}

	case VIDIOC_G_INPUT:
		*(int *)data = 0;
		break;

	case VIDIOC_S_INPUT:
		if (*(int *)data != 0)
			err = EINVAL;
		break;

	case VIDIOC_ENUM_FMT: {
		struct v4l2_fmtdesc *f = (struct v4l2_fmtdesc *)data;
		uint32_t idx = f->index;
		uint32_t type = f->type;

		if (type != V4L2_BUF_TYPE_VIDEO_CAPTURE ||
		    idx >= WCI720P_NUM_FORMATS) {
			err = EINVAL;
			break;
		}
		memset(f, 0, sizeof(*f));
		f->index = idx;
		f->type = type;
		f->flags = wci720p_formats[idx].flags;
		strlcpy((char *)f->description,
		    wci720p_formats[idx].name, sizeof(f->description));
		f->pixelformat = wci720p_formats[idx].pixelformat;
		break;
	}

	case VIDIOC_G_FMT: {
		struct v4l2_format *fmt = (struct v4l2_format *)data;

		if (fmt->type != V4L2_BUF_TYPE_VIDEO_CAPTURE) {
			err = EINVAL;
			break;
		}
		wci720p_fill_pix_format(&fmt->fmt.pix,
		    sc->sc_cur_fmt, sc->sc_cur_frame);
		break;
	}

	case VIDIOC_TRY_FMT:
	case VIDIOC_S_FMT: {
		struct v4l2_format *fmt = (struct v4l2_format *)data;
		const struct wci720p_format_desc *fd;
		const struct wci720p_frame_desc *frm;

		if (fmt->type != V4L2_BUF_TYPE_VIDEO_CAPTURE) {
			err = EINVAL;
			break;
		}
		if (cmd == VIDIOC_S_FMT) {
			err = wci720p_claim_owner(sc, cl);
			if (err != 0)
				break;
			if (sc->sc_streaming) {
				err = EBUSY;
				break;
			}
		}

		fd = wci720p_find_format(fmt->fmt.pix.pixelformat);
		frm = wci720p_find_closest_frame(fd,
		    fmt->fmt.pix.width, fmt->fmt.pix.height);
		wci720p_fill_pix_format(&fmt->fmt.pix, fd, frm);

		if (cmd == VIDIOC_S_FMT) {
			sc->sc_cur_fmt = fd;
			sc->sc_cur_frame = frm;
			sc->sc_cur_interval = frm->default_interval;
		}
		break;
	}

	case VIDIOC_ENUM_FRAMESIZES: {
		struct v4l2_frmsizeenum *fse = (struct v4l2_frmsizeenum *)data;
		const struct wci720p_format_desc *fd = NULL;
		uint32_t idx = fse->index;
		uint32_t pfmt = fse->pixel_format;
		int i;

		for (i = 0; i < WCI720P_NUM_FORMATS; i++) {
			if (wci720p_formats[i].pixelformat == pfmt) {
				fd = &wci720p_formats[i];
				break;
			}
		}
		if (fd == NULL || idx >= fd->num_frames) {
			err = EINVAL;
			break;
		}
		memset(fse, 0, sizeof(*fse));
		fse->index = idx;
		fse->pixel_format = pfmt;
		fse->type = V4L2_FRMSIZE_TYPE_DISCRETE;
		fse->discrete.width = fd->frames[idx].width;
		fse->discrete.height = fd->frames[idx].height;
		break;
	}

	case VIDIOC_ENUM_FRAMEINTERVALS: {
		struct v4l2_frmivalenum *fie = (struct v4l2_frmivalenum *)data;
		const struct wci720p_format_desc *fd = NULL;
		const struct wci720p_frame_desc *frm = NULL;
		uint32_t idx = fie->index;
		uint32_t pfmt = fie->pixel_format;
		uint32_t w = fie->width, h = fie->height;
		int i;

		for (i = 0; i < WCI720P_NUM_FORMATS; i++) {
			if (wci720p_formats[i].pixelformat == pfmt) {
				fd = &wci720p_formats[i];
				break;
			}
		}
		if (fd == NULL) {
			err = EINVAL;
			break;
		}
		for (i = 0; i < fd->num_frames; i++) {
			if (fd->frames[i].width == w &&
			    fd->frames[i].height == h) {
				frm = &fd->frames[i];
				break;
			}
		}
		if (frm == NULL || idx >= frm->num_intervals) {
			err = EINVAL;
			break;
		}
		memset(fie, 0, sizeof(*fie));
		fie->index = idx;
		fie->pixel_format = pfmt;
		fie->width = w;
		fie->height = h;
		fie->type = V4L2_FRMIVAL_TYPE_DISCRETE;
		fie->discrete.numerator = frm->intervals[idx];
		fie->discrete.denominator = 10000000; /* 100 ns units */
		break;
	}

	case VIDIOC_G_PARM: {
		struct v4l2_streamparm *sp = (struct v4l2_streamparm *)data;

		if (sp->type != V4L2_BUF_TYPE_VIDEO_CAPTURE) {
			err = EINVAL;
			break;
		}
		memset(&sp->parm.capture, 0, sizeof(sp->parm.capture));
		sp->parm.capture.capability = V4L2_CAP_TIMEPERFRAME;
		sp->parm.capture.timeperframe.numerator = sc->sc_cur_interval;
		sp->parm.capture.timeperframe.denominator = 10000000;
		sp->parm.capture.readbuffers = WCI720P_DEFAULT_BUFFERS;
		break;
	}

	case VIDIOC_S_PARM: {
		struct v4l2_streamparm *sp = (struct v4l2_streamparm *)data;
		const struct wci720p_frame_desc *frm = sc->sc_cur_frame;
		uint64_t req_ival64;
		uint32_t req_ival, best_ival;
		uint64_t best_diff = UINT64_MAX;
		int i;

		if (sp->type != V4L2_BUF_TYPE_VIDEO_CAPTURE) {
			err = EINVAL;
			break;
		}
		err = wci720p_claim_owner(sc, cl);
		if (err != 0)
			break;
		if (sc->sc_streaming) {
			err = EBUSY;
			break;
		}

		if (sp->parm.capture.timeperframe.denominator > 0) {
			req_ival64 = (uint64_t)sp->parm.capture.timeperframe.numerator *
			    10000000ULL / sp->parm.capture.timeperframe.denominator;
			req_ival = (req_ival64 > UINT32_MAX) ?
			    UINT32_MAX : (uint32_t)req_ival64;
		} else {
			req_ival = frm->default_interval;
		}

		best_ival = frm->default_interval;
		for (i = 0; i < frm->num_intervals; i++) {
			int64_t d = (int64_t)frm->intervals[i] - (int64_t)req_ival;
			uint64_t ad = (d < 0) ? (uint64_t)(-d) : (uint64_t)d;
			if (ad < best_diff) {
				best_diff = ad;
				best_ival = frm->intervals[i];
			}
		}
		sc->sc_cur_interval = best_ival;
		memset(&sp->parm.capture, 0, sizeof(sp->parm.capture));
		sp->parm.capture.capability = V4L2_CAP_TIMEPERFRAME;
		sp->parm.capture.timeperframe.numerator = best_ival;
		sp->parm.capture.timeperframe.denominator = 10000000;
		sp->parm.capture.readbuffers = WCI720P_DEFAULT_BUFFERS;
		break;
	}

	case VIDIOC_REQBUFS: {
		struct v4l2_requestbuffers *rb =
		    (struct v4l2_requestbuffers *)data;

		if (rb->type != V4L2_BUF_TYPE_VIDEO_CAPTURE ||
		    rb->memory != V4L2_MEMORY_MMAP) {
			err = EINVAL;
			break;
		}
		err = wci720p_claim_owner(sc, cl);
		if (err != 0)
			break;
		if (sc->sc_streaming) {
			err = EBUSY;
			break;
		}

		err = wci720p_alloc_buffers(sc, rb->count);
		if (err != 0)
			break;
		rb->count = sc->sc_num_bufs;
		if (sc->sc_num_bufs == 0)
			sc->sc_owner = NULL;
		break;
	}

	case VIDIOC_QUERYBUF: {
		struct v4l2_buffer *vb = (struct v4l2_buffer *)data;

		if (vb->type != V4L2_BUF_TYPE_VIDEO_CAPTURE ||
		    vb->index >= sc->sc_num_bufs) {
			err = EINVAL;
			break;
		}
		if (sc->sc_owner != cl) {
			err = EBUSY;
			break;
		}

		mtx_lock(&sc->sc_mtx);
		wci720p_fill_v4l2_buf(vb, &sc->sc_bufs[vb->index]);
		mtx_unlock(&sc->sc_mtx);
		break;
	}

	case VIDIOC_QBUF: {
		struct v4l2_buffer *vb = (struct v4l2_buffer *)data;
		struct wci720p_buffer *buf;

		if (vb->type != V4L2_BUF_TYPE_VIDEO_CAPTURE ||
		    vb->memory != V4L2_MEMORY_MMAP ||
		    vb->index >= sc->sc_num_bufs) {
			err = EINVAL;
			break;
		}
		if (sc->sc_owner != cl) {
			err = EBUSY;
			break;
		}

		mtx_lock(&sc->sc_mtx);
		buf = &sc->sc_bufs[vb->index];
		if (buf->state != WCI720P_BUF_IDLE) {
			mtx_unlock(&sc->sc_mtx);
			err = EINVAL;
			break;
		}
		buf->bytesused = 0;
		buf->state = WCI720P_BUF_QUEUED;
		buf->flags = V4L2_BUF_FLAG_QUEUED;
		TAILQ_INSERT_TAIL(&sc->sc_queued, buf, entry);
		wci720p_fill_v4l2_buf(vb, buf);
		mtx_unlock(&sc->sc_mtx);
		break;
	}

	case VIDIOC_STREAMON: {
		int type = *(int *)data;

		if (type != V4L2_BUF_TYPE_VIDEO_CAPTURE) {
			err = EINVAL;
			break;
		}
		if (sc->sc_owner != cl) {
			err = EBUSY;
			break;
		}
		if (sc->sc_num_bufs == 0) {
			err = EINVAL;
			break;
		}
		err = wci720p_uvc_start_streaming(sc);
		break;
	}

	case VIDIOC_STREAMOFF: {
		int type = *(int *)data;

		if (type != V4L2_BUF_TYPE_VIDEO_CAPTURE) {
			err = EINVAL;
			break;
		}
		if (sc->sc_owner != cl) {
			err = EBUSY;
			break;
		}
		wci720p_uvc_stop_streaming(sc);
		break;
	}

	case VIDIOC_QUERYCTRL: {
		struct v4l2_queryctrl *qc = (struct v4l2_queryctrl *)data;
		const struct wci720p_ctrl_desc *cd;
		int32_t minv = 0, maxv = 1, stepv = 1, defv = 0;

		cd = wci720p_find_ctrl(qc->id);
		if (cd == NULL) {
			err = EINVAL;
			break;
		}

		(void)wci720p_uvc_ctrl_query(sc, cd, UVC_GET_MIN, &minv);
		(void)wci720p_uvc_ctrl_query(sc, cd, UVC_GET_MAX, &maxv);
		(void)wci720p_uvc_ctrl_query(sc, cd, UVC_GET_RES, &stepv);
		(void)wci720p_uvc_ctrl_query(sc, cd, UVC_GET_DEF, &defv);
		if (stepv <= 0)
			stepv = 1;

		memset(qc, 0, sizeof(*qc));
		qc->id = cd->v4l2_id;
		qc->type = cd->v4l2_type;
		strlcpy((char *)qc->name, cd->name, sizeof(qc->name));
		qc->minimum = minv;
		qc->maximum = maxv;
		qc->step = stepv;
		qc->default_value = defv;
		break;
	}

	case VIDIOC_G_CTRL: {
		struct v4l2_control *vc = (struct v4l2_control *)data;
		const struct wci720p_ctrl_desc *cd = wci720p_find_ctrl(vc->id);

		if (cd == NULL) {
			err = EINVAL;
			break;
		}
		err = wci720p_uvc_ctrl_query(sc, cd, UVC_GET_CUR, &vc->value);
		break;
	}

	case VIDIOC_S_CTRL: {
		struct v4l2_control *vc = (struct v4l2_control *)data;
		const struct wci720p_ctrl_desc *cd = wci720p_find_ctrl(vc->id);

		if (cd == NULL) {
			err = EINVAL;
			break;
		}
		if (sc->sc_owner != NULL && sc->sc_owner != cl) {
			err = EBUSY;
			break;
		}
		err = wci720p_uvc_ctrl_set(sc, cd, vc->value);
		break;
	}

	default:
		err = ENOTTY;
		break;
	}

	sx_xunlock(&sc->sc_sx);
	return (err);
}

int
wci720p_v4l2_attach(struct wci720p_softc *sc)
{
	struct make_dev_args args;
	int unit, err;

	make_dev_args_init(&args);
	args.mda_flags = MAKEDEV_WAITOK | MAKEDEV_CHECKNAME;
	args.mda_devsw = &wci720p_cdevsw;
	/*
	 * Restrictive default permissions (root:wheel 0600).
	 * Grant non-root access via /etc/devfs.rules using a dedicated group
	 * (e.g. "video" or "webcamd") instead of the privileged "operator" group.
	 */
	args.mda_uid = UID_ROOT;
	args.mda_gid = GID_WHEEL;
	args.mda_mode = 0600;
	args.mda_si_drv1 = sc;

	/* Find the first free /dev/videoN node (0..15) */
	for (unit = 0; unit < 16; unit++) {
		err = make_dev_s(&args, &sc->sc_cdev, "video%d", unit);
		if (err == 0) {
			device_printf(sc->sc_dev,
			    "registered V4L2 device /dev/video%d\n", unit);
			return (0);
		}
		if (err != EEXIST)
			return (err);
	}

	/* Fallback if /dev/video0..15 are all occupied */
	err = make_dev_s(&args, &sc->sc_cdev, "wci720p%d",
	    device_get_unit(sc->sc_dev));
	if (err == 0) {
		device_printf(sc->sc_dev,
		    "registered V4L2 device /dev/wci720p%d\n",
		    device_get_unit(sc->sc_dev));
	}
	return (err);
}

void
wci720p_v4l2_detach(struct wci720p_softc *sc)
{
	if (sc->sc_cdev != NULL) {
		destroy_dev(sc->sc_cdev);
		sc->sc_cdev = NULL;
	}
}
