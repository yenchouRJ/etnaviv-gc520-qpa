/*
 * t_jpeg_dec — decode JPEG files with the Hantro JPEG decoder (V4L2 mem2mem, no gstreamer).
 *
 *   t_jpeg_dec [-d /dev/videoN] [-f nv12|xrgb|rgb565] [-s WxH] [-n loops] [-o outdir] [-x | -E | -M] img.jpg...
 *
 *   -s WxH   scale to WxH on the CAPTURE side (PP scaler); default: the picture size
 *   -n N     decode each image N times (timing; the last result is written)
 *   -o dir   write dir/<name>.<fmt> (the whole CAPTURE buffer, bytesperline = width) and
 *            dir/<name>.size ("W H CW CH": CAPTURE buffer size, visible rectangle)
 *   -x       the image is expected to be rejected: pass when the job fails cleanly (error flag /
 *            ioctl error), fail when it decodes or hangs
 *   -M       OUTPUT format 16 pixels wider than the picture, no event subscription: a client
 *            outside the source change flow must get a job error, not a stall (use with -x)
 *   -E       SOURCE_CHANGE test: all images go through ONE fd in the given order, like a stream.
 *            The OUTPUT format starts as 64x64; CAPTURE is set up only after the event, and again
 *            after every size change (drain to LAST, STREAMOFF, G_FMT, REQBUFS, STREAMON).
 *            Pass when every image decodes, one event arrives per size change (plus the first)
 *            and the old size ends with a LAST buffer.  -f/-s/-o as above.
 *
 * The OUTPUT format gets the picture size read from the first SOF marker, like a parser would
 * tell it.  One fd per image.  Exit code 0 when every image behaved as expected.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <linux/videodev2.h>

#define TMO_MS 5000

static int out_mismatch;

static double now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

/* Picture size of the first SOFn marker; 0 when there is none */
static int jpeg_size(const unsigned char *b, size_t n, unsigned *w, unsigned *h)
{
	size_t i = 2;

	if (n < 4 || b[0] != 0xff || b[1] != 0xd8)
		return -1;
	while (i + 4 <= n) {
		unsigned m, len;

		if (b[i] != 0xff) {
			i++;
			continue;
		}
		m = b[i + 1];
		if (m == 0xff) {
			i++;
			continue;
		}
		if (m == 0xd8 || m == 0x01 || (m >= 0xd0 && m <= 0xd7) || m == 0) {
			i += 2;
			continue;
		}
		len = b[i + 2] << 8 | b[i + 3];
		if (m >= 0xc0 && m <= 0xcf && m != 0xc4 && m != 0xc8 && m != 0xcc && i + 9 <= n) {
			*h = b[i + 5] << 8 | b[i + 6];
			*w = b[i + 7] << 8 | b[i + 8];
			return 0;
		}
		i += 2 + len;
	}
	return -1;
}

struct buf { void *p; size_t len; };

static int xioctl(int fd, unsigned long r, void *a)
{
	int e;

	do { e = ioctl(fd, r, a); } while (e < 0 && errno == EINTR);
	return e;
}

static int wait_dq(int fd, unsigned type, struct v4l2_buffer *vb, struct v4l2_plane *pl)
{
	struct pollfd p = { .fd = fd, .events = POLLIN | POLLOUT };
	double t0 = now_ms();

	for (;;) {
		memset(vb, 0, sizeof(*vb));
		memset(pl, 0, sizeof(*pl));
		vb->type = type;
		vb->memory = V4L2_MEMORY_MMAP;
		vb->m.planes = pl;
		vb->length = 1;
		if (!xioctl(fd, VIDIOC_DQBUF, vb))
			return 0;
		if (errno != EAGAIN)
			return -errno;
		if (now_ms() - t0 > TMO_MS)
			return -ETIMEDOUT;
		poll(&p, 1, 100);
	}
}

static int decode(const char *dev, const char *path, unsigned fmt, const char *ext, unsigned sw,
		  unsigned sh, int loops, const char *outdir, int expect_fail)
{
	unsigned char *img;
	FILE *f = fopen(path, "rb");
	long n;
	unsigned w = 64, h = 64, cw, ch, i;
	int fd, ret = 1, ok = 0;
	struct v4l2_format fo = {}, fc = {};
	struct v4l2_requestbuffers rb = {};
	struct v4l2_buffer vb = {};
	struct v4l2_plane pl = {};
	struct v4l2_selection sel = {};
	struct buf bo = {}, bc = {};
	unsigned type;
	double t0, t1, best = 1e9, sum = 0;
	const char *name = strrchr(path, '/') ? strrchr(path, '/') + 1 : path;
	char msg[160] = "";
	int err = 0;

	if (!f) {
		perror(path);
		return 1;
	}
	fseek(f, 0, SEEK_END);
	n = ftell(f);
	fseek(f, 0, SEEK_SET);
	img = malloc(n ? n : 1);
	if (fread(img, 1, n, f) != (size_t)n) {
		fclose(f);
		return 1;
	}
	fclose(f);
	if (jpeg_size(img, n, &w, &h))
		w = h = 64;		/* no usable header: let the driver reject it */

	fd = open(dev, O_RDWR | O_NONBLOCK);
	if (fd < 0) {
		perror(dev);
		return 1;
	}

	fo.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	fo.fmt.pix_mp.width = w + (out_mismatch ? 16 : 0);
	fo.fmt.pix_mp.height = h;
	fo.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_JPEG;
	fo.fmt.pix_mp.num_planes = 1;
	fo.fmt.pix_mp.plane_fmt[0].sizeimage = (n + 4095) & ~4095L;
	if (fo.fmt.pix_mp.plane_fmt[0].sizeimage < 65536)
		fo.fmt.pix_mp.plane_fmt[0].sizeimage = 65536;
	if (xioctl(fd, VIDIOC_S_FMT, &fo)) {
		snprintf(msg, sizeof(msg), "S_FMT(OUTPUT) %s", strerror(errno));
		goto out;
	}

	if (fo.fmt.pix_mp.pixelformat != V4L2_PIX_FMT_JPEG) {
		snprintf(msg, sizeof(msg), "driver has no JPEG decoder (OUTPUT format %.4s)", (char *)&fo.fmt.pix_mp.pixelformat);
		goto out;
	}

	fc.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	fc.fmt.pix_mp.width = sw ? sw : w;
	fc.fmt.pix_mp.height = sh ? sh : h;
	fc.fmt.pix_mp.pixelformat = fmt;
	fc.fmt.pix_mp.num_planes = 1;
	if (xioctl(fd, VIDIOC_S_FMT, &fc)) {
		snprintf(msg, sizeof(msg), "S_FMT(CAPTURE) %s", strerror(errno));
		goto out;
	}
	cw = fc.fmt.pix_mp.width;
	ch = fc.fmt.pix_mp.height;
	if (fc.fmt.pix_mp.pixelformat != fmt) {
		snprintf(msg, sizeof(msg), "CAPTURE format %.4s not accepted", (char *)&fc.fmt.pix_mp.pixelformat);
		goto out;
	}

	/* visible rectangle */
	sel.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	sel.target = V4L2_SEL_TGT_COMPOSE;
	if (xioctl(fd, VIDIOC_G_SELECTION, &sel)) {
		fprintf(stderr, "G_SELECTION(CAPTURE, COMPOSE): %s\n", strerror(errno));
		sel.r.width = sel.r.height = 0;
	}

	rb.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	rb.memory = V4L2_MEMORY_MMAP;
	rb.count = 1;
	if (xioctl(fd, VIDIOC_REQBUFS, &rb)) {
		snprintf(msg, sizeof(msg), "REQBUFS(OUTPUT) %s", strerror(errno));
		goto out;
	}
	rb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	if (xioctl(fd, VIDIOC_REQBUFS, &rb)) {
		snprintf(msg, sizeof(msg), "REQBUFS(CAPTURE) %s", strerror(errno));
		goto out;
	}

	for (i = 0; i < 2; i++) {
		struct buf *b = i ? &bc : &bo;

		memset(&vb, 0, sizeof(vb));
		memset(&pl, 0, sizeof(pl));
		vb.type = i ? V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE : V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
		vb.memory = V4L2_MEMORY_MMAP;
		vb.m.planes = &pl;
		vb.length = 1;
		if (xioctl(fd, VIDIOC_QUERYBUF, &vb)) {
			snprintf(msg, sizeof(msg), "QUERYBUF %s", strerror(errno));
			goto out;
		}
		b->len = pl.length;
		b->p = mmap(NULL, pl.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, pl.m.mem_offset);
		if (b->p == MAP_FAILED) {
			snprintf(msg, sizeof(msg), "mmap %s", strerror(errno));
			goto out;
		}
	}
	if ((size_t)n > bo.len) {
		snprintf(msg, sizeof(msg), "image larger than the OUTPUT buffer");
		goto out;
	}
	memcpy(bo.p, img, n);
	memset(bc.p, 0x55, bc.len);

	type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	if (xioctl(fd, VIDIOC_STREAMON, &type)) {
		snprintf(msg, sizeof(msg), "STREAMON(OUTPUT) %s", strerror(errno));
		goto out;
	}
	type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	if (xioctl(fd, VIDIOC_STREAMON, &type)) {
		snprintf(msg, sizeof(msg), "STREAMON(CAPTURE) %s", strerror(errno));
		goto out;
	}

	for (i = 0; i < (unsigned)loops; i++) {
		struct v4l2_buffer q = {};
		struct v4l2_plane qp = {};
		int r;

		t0 = now_ms();
		qp.bytesused = n;
		qp.length = bo.len;
		q.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
		q.memory = V4L2_MEMORY_MMAP;
		q.m.planes = &qp;
		q.length = 1;
		q.index = 0;
		if (xioctl(fd, VIDIOC_QBUF, &q)) {
			snprintf(msg, sizeof(msg), "QBUF(OUTPUT) %s", strerror(errno));
			goto out;
		}
		memset(&q, 0, sizeof(q));
		memset(&qp, 0, sizeof(qp));
		q.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
		q.memory = V4L2_MEMORY_MMAP;
		q.m.planes = &qp;
		q.length = 1;
		if (xioctl(fd, VIDIOC_QBUF, &q)) {
			snprintf(msg, sizeof(msg), "QBUF(CAPTURE) %s", strerror(errno));
			goto out;
		}
		r = wait_dq(fd, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, &vb, &pl);
		if (r) {
			snprintf(msg, sizeof(msg), "no decoded buffer: %s", strerror(-r));
			err = r == -ETIMEDOUT ? 2 : 1;	/* 2 = hang */
			goto out;
		}
		t1 = now_ms();
		{
			unsigned flags = vb.flags;
			struct v4l2_buffer vo;
			struct v4l2_plane po;

			if (wait_dq(fd, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, &vo, &po))
				flags |= V4L2_BUF_FLAG_ERROR;
			flags |= vo.flags & V4L2_BUF_FLAG_ERROR;
			if (flags & V4L2_BUF_FLAG_ERROR) {
				snprintf(msg, sizeof(msg), "decode failed (buffer error flag)");
				err = 1;
				goto out;
			}
		}
		if (t1 - t0 < best)
			best = t1 - t0;
		sum += t1 - t0;
	}
	ok = 1;

	if (outdir && ok && !expect_fail) {
		char p[512];
		FILE *o;

		snprintf(p, sizeof(p), "%s/%.*s.%s", outdir, (int)(strlen(name) - 4), name, ext);
		o = fopen(p, "wb");
		if (o) {
			fwrite(bc.p, 1, pl.bytesused ?: fc.fmt.pix_mp.plane_fmt[0].sizeimage, o);
			fclose(o);
		}
		snprintf(p, sizeof(p), "%s/%.*s.size", outdir, (int)(strlen(name) - 4), name);
		o = fopen(p, "w");
		if (o) {
			fprintf(o, "%u %u %u %u\n", cw, ch, sel.r.width, sel.r.height);
			fclose(o);
		}
	}

out:
	if (bo.p && bo.p != MAP_FAILED)
		munmap(bo.p, bo.len);
	if (bc.p && bc.p != MAP_FAILED)
		munmap(bc.p, bc.len);
	close(fd);
	free(img);
	if (expect_fail) {
		if (ok)
			printf("FAIL %s: decoded but a clean rejection was expected\n", name);
		else if (err == 2)
			printf("FAIL %s: HANG (%s)\n", name, msg);
		else
			printf("PASS %s: rejected (%s)\n", name, msg);
		ret = ok || err == 2;
	} else if (ok) {
		printf("PASS %s: %ux%u -> %ux%u visible %ux%u, %.1f ms (avg %.1f of %d)\n", name, w, h,
		       cw, ch, sel.r.width, sel.r.height, best, sum / loops, loops);
		ret = 0;
	} else {
		printf("FAIL %s: %s\n", name, msg);
		ret = 1;
	}
	fflush(stdout);
	return ret;
}

/* ---- SOURCE_CHANGE test: a stream of images with different sizes on one fd (-E) ---- */

#define NCAP 3

struct es {
	int fd, cap_on;
	unsigned fmt, sw, sh;
	struct buf cap[NCAP];
};

static int ev_cap_stop(struct es *e)
{
	struct v4l2_requestbuffers rb = {};
	unsigned type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, i;

	if (!e->cap_on)
		return 0;
	xioctl(e->fd, VIDIOC_STREAMOFF, &type);
	for (i = 0; i < NCAP; i++)
		if (e->cap[i].p && e->cap[i].p != MAP_FAILED)
			munmap(e->cap[i].p, e->cap[i].len);
	memset(e->cap, 0, sizeof(e->cap));
	rb.type = type;
	rb.memory = V4L2_MEMORY_MMAP;
	rb.count = 0;
	e->cap_on = 0;
	return xioctl(e->fd, VIDIOC_REQBUFS, &rb);
}

/* G_FMT (+ S_FMT to the wanted format/size), REQBUFS, queue all, STREAMON */
static int ev_cap_start(struct es *e, struct v4l2_format *fc, struct v4l2_selection *sel)
{
	struct v4l2_requestbuffers rb = {};
	unsigned type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, i;

	memset(fc, 0, sizeof(*fc));
	fc->type = type;
	if (xioctl(e->fd, VIDIOC_G_FMT, fc))
		return -1;
	fc->fmt.pix_mp.pixelformat = e->fmt;
	if (e->sw) {
		fc->fmt.pix_mp.width = e->sw;
		fc->fmt.pix_mp.height = e->sh;
	}
	if (xioctl(e->fd, VIDIOC_S_FMT, fc) || fc->fmt.pix_mp.pixelformat != e->fmt)
		return -2;
	memset(sel, 0, sizeof(*sel));
	sel->type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	sel->target = V4L2_SEL_TGT_COMPOSE;
	if (xioctl(e->fd, VIDIOC_G_SELECTION, sel))
		sel->r.width = sel->r.height = 0;
	rb.type = type;
	rb.memory = V4L2_MEMORY_MMAP;
	rb.count = NCAP;
	if (xioctl(e->fd, VIDIOC_REQBUFS, &rb) || rb.count < NCAP)
		return -3;
	for (i = 0; i < NCAP; i++) {
		struct v4l2_buffer vb = {};
		struct v4l2_plane pl = {};

		vb.type = type;
		vb.memory = V4L2_MEMORY_MMAP;
		vb.index = i;
		vb.m.planes = &pl;
		vb.length = 1;
		if (xioctl(e->fd, VIDIOC_QUERYBUF, &vb))
			return -4;
		e->cap[i].len = pl.length;
		e->cap[i].p = mmap(NULL, pl.length, PROT_READ | PROT_WRITE, MAP_SHARED, e->fd, pl.m.mem_offset);
		if (e->cap[i].p == MAP_FAILED)
			return -5;
		memset(e->cap[i].p, 0x55, pl.length);
		memset(&pl, 0, sizeof(pl));
		pl.length = e->cap[i].len;
		if (xioctl(e->fd, VIDIOC_QBUF, &vb))
			return -6;
	}
	if (xioctl(e->fd, VIDIOC_STREAMON, &type))
		return -7;
	e->cap_on = 1;
	return 0;
}

static unsigned ev_hash(const unsigned char *p, size_t n)
{
	unsigned h = 2166136261u;

	while (n--)
		h = (h ^ *p++) * 16777619u;
	return h;
}

static int run_events(const char *dev, char **files, int nfiles, unsigned fmt, const char *ext,
		      unsigned sw, unsigned sh, const char *outdir)
{
	struct es e = { .fmt = fmt, .sw = sw, .sh = sh };
	struct v4l2_event_subscription sub = { .type = V4L2_EVENT_SOURCE_CHANGE };
	struct v4l2_format fo = {}, fc = {};
	struct v4l2_requestbuffers rb = {};
	struct v4l2_selection sel = {};
	struct buf bo = {};
	unsigned char **img = calloc(nfiles, sizeof(*img));
	long *len = calloc(nfiles, sizeof(*len));
	unsigned *iw = calloc(nfiles, sizeof(unsigned)), *ih = calloc(nfiles, sizeof(unsigned));
	long maxn = 0;
	int i, nev = 0, nlast = 0, expect_ev = 1, fails = 0, ret = 1;
	unsigned type, pw = 0, ph = 0;

	for (i = 0; i < nfiles; i++) {
		FILE *f = fopen(files[i], "rb");

		if (!f) {
			perror(files[i]);
			goto out;
		}
		fseek(f, 0, SEEK_END);
		len[i] = ftell(f);
		fseek(f, 0, SEEK_SET);
		img[i] = malloc(len[i]);
		if (fread(img[i], 1, len[i], f) != (size_t)len[i] || jpeg_size(img[i], len[i], &iw[i], &ih[i])) {
			fprintf(stderr, "%s: not a usable JPEG\n", files[i]);
			fclose(f);
			goto out;
		}
		fclose(f);
		if (len[i] > maxn)
			maxn = len[i];
		/* the driver switches on a change of the 16-aligned size */
		if (i && (((iw[i] + 15) & ~15u) != ((pw + 15) & ~15u) || ((ih[i] + 15) & ~15u) != ((ph + 15) & ~15u)))
			expect_ev++;
		pw = iw[i];
		ph = ih[i];
	}

	e.fd = open(dev, O_RDWR | O_NONBLOCK);
	if (e.fd < 0) {
		perror(dev);
		goto out;
	}
	if (xioctl(e.fd, VIDIOC_SUBSCRIBE_EVENT, &sub)) {
		printf("SKIP events: SOURCE_CHANGE not available (%s)\n", strerror(errno));
		ret = 0;
		goto out;
	}

	fo.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	fo.fmt.pix_mp.width = fo.fmt.pix_mp.height = 64;	/* the real size comes with the event */
	fo.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_JPEG;
	fo.fmt.pix_mp.num_planes = 1;
	fo.fmt.pix_mp.plane_fmt[0].sizeimage = (maxn + 4095) & ~4095L;
	if (xioctl(e.fd, VIDIOC_S_FMT, &fo)) {
		perror("S_FMT(OUTPUT)");
		goto out;
	}
	rb.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	rb.memory = V4L2_MEMORY_MMAP;
	rb.count = 1;
	if (xioctl(e.fd, VIDIOC_REQBUFS, &rb)) {
		perror("REQBUFS(OUTPUT)");
		goto out;
	}
	{
		struct v4l2_buffer vb = {};
		struct v4l2_plane pl = {};

		vb.type = rb.type;
		vb.memory = V4L2_MEMORY_MMAP;
		vb.m.planes = &pl;
		vb.length = 1;
		if (xioctl(e.fd, VIDIOC_QUERYBUF, &vb))
			goto out;
		bo.len = pl.length;
		bo.p = mmap(NULL, pl.length, PROT_READ | PROT_WRITE, MAP_SHARED, e.fd, pl.m.mem_offset);
		if (bo.p == MAP_FAILED)
			goto out;
	}
	type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	if (xioctl(e.fd, VIDIOC_STREAMON, &type)) {
		perror("STREAMON(OUTPUT)");
		goto out;
	}

	for (i = 0; i < nfiles; i++) {
		struct v4l2_buffer q = {}, vb;
		struct v4l2_plane qp = {}, pl;
		struct pollfd p = { .fd = e.fd, .events = POLLIN | POLLOUT | POLLPRI };
		const char *name = strrchr(files[i], '/') ? strrchr(files[i], '/') + 1 : files[i];
		double t0 = now_ms();
		int got = 0, out_done = 0, changed = 0;
		unsigned bytes = 0, flags = 0, cw = 0, ch = 0;

		memcpy(bo.p, img[i], len[i]);
		qp.bytesused = len[i];
		qp.length = bo.len;
		q.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
		q.memory = V4L2_MEMORY_MMAP;
		q.m.planes = &qp;
		q.length = 1;
		if (xioctl(e.fd, VIDIOC_QBUF, &q)) {
			printf("FAIL %s: QBUF(OUTPUT) %s\n", name, strerror(errno));
			fails++;
			break;
		}

		while (!(got && out_done)) {
			struct v4l2_event ev = {};

			if (now_ms() - t0 > TMO_MS) {
				printf("FAIL %s: HANG (events %d, capture %s)\n", name, nev, e.cap_on ? "on" : "off");
				fails++;
				goto done;
			}
			poll(&p, 1, 100);
			if (!xioctl(e.fd, VIDIOC_DQEVENT, &ev) && ev.type == V4L2_EVENT_SOURCE_CHANGE) {
				int r, lastseen = !e.cap_on;

				nev++;
				changed = 1;
				/* drain the old size up to the LAST buffer, then restart CAPTURE */
				while (!lastseen && now_ms() - t0 < TMO_MS) {
					r = wait_dq(e.fd, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, &vb, &pl);
					if (r == -EPIPE) {
						lastseen = 1;
						nlast++;
					} else if (!r && (vb.flags & V4L2_BUF_FLAG_LAST)) {
						lastseen = 1;
						nlast++;
						if (pl.bytesused) {
							printf("FAIL %s: LAST buffer has bytesused %u (want 0)\n",
							       name, pl.bytesused);
							fails++;
						}
					} else if (r) {
						break;
					}
				}
				if (!lastseen) {
					printf("FAIL %s: no LAST buffer after SOURCE_CHANGE\n", name);
					fails++;
					goto done;
				}
				ev_cap_stop(&e);
				r = ev_cap_start(&e, &fc, &sel);
				if (r) {
					printf("FAIL %s: CAPTURE restart failed (%d, %s)\n", name, r, strerror(errno));
					fails++;
					goto done;
				}
				continue;
			}
			if (!e.cap_on)
				continue;
			if (!got) {
				memset(&vb, 0, sizeof(vb));
				memset(&pl, 0, sizeof(pl));
				vb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
				vb.memory = V4L2_MEMORY_MMAP;
				vb.m.planes = &pl;
				vb.length = 1;
				if (!xioctl(e.fd, VIDIOC_DQBUF, &vb)) {
					got = 1;
					flags = vb.flags;
					bytes = pl.bytesused;
					cw = fc.fmt.pix_mp.width;
					ch = fc.fmt.pix_mp.height;
					if (vb.index < NCAP && outdir) {
						char path[512];
						FILE *o;

						snprintf(path, sizeof(path), "%s/%.*s.%s", outdir, (int)(strlen(name) - 4), name, ext);
						o = fopen(path, "wb");
						if (o) {
							fwrite(e.cap[vb.index].p, 1, bytes ? bytes : e.cap[vb.index].len, o);
							fclose(o);
						}
						snprintf(path, sizeof(path), "%s/%.*s.size", outdir, (int)(strlen(name) - 4), name);
						o = fopen(path, "w");
						if (o) {
							fprintf(o, "%u %u %u %u\n", cw, ch, sel.r.width, sel.r.height);
							fclose(o);
						}
					}
					printf("  %s: capture %ux%u visible %ux%u hash %08x\n", name, cw, ch, sel.r.width,
					       sel.r.height, ev_hash(e.cap[vb.index].p, bytes ? bytes : e.cap[vb.index].len));
					/* hand the buffer back */
					memset(&pl, 0, sizeof(pl));
					pl.length = e.cap[vb.index].len;
					xioctl(e.fd, VIDIOC_QBUF, &vb);
				}
			}
			if (!out_done) {
				struct v4l2_buffer vo = {};
				struct v4l2_plane po = {};

				vo.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
				vo.memory = V4L2_MEMORY_MMAP;
				vo.m.planes = &po;
				vo.length = 1;
				if (!xioctl(e.fd, VIDIOC_DQBUF, &vo)) {
					out_done = 1;
					flags |= vo.flags & V4L2_BUF_FLAG_ERROR;
				}
			}
		}
		if (flags & V4L2_BUF_FLAG_ERROR) {
			printf("FAIL %s: buffer error flag\n", name);
			fails++;
		} else if (flags & V4L2_BUF_FLAG_LAST) {
			printf("FAIL %s: decoded buffer carries LAST\n", name);
			fails++;
		} else {
			unsigned wantw = sw ? sw : iw[i], wanth = sh ? sh : ih[i];
			/* native output keeps the 16-aligned picture (no crop without a visible-size S_FMT) */
			unsigned maxw = sw ? sw : (wantw + 15) & ~15u, maxh = sh ? sh : (wanth + 15) & ~15u;

			if (sel.r.width < wantw || sel.r.width > maxw) {
				printf("FAIL %s: visible width %u, expected %u..%u\n", name, sel.r.width, wantw, maxw);
				fails++;
			} else if (sel.r.height < wanth || sel.r.height > maxh) {
				printf("FAIL %s: visible height %u, expected %u..%u\n", name, sel.r.height, wanth, maxh);
				fails++;
			} else {
				printf("PASS %s: %ux%u%s\n", name, iw[i], ih[i], changed ? " (after SOURCE_CHANGE)" : "");
			}
		}
	}
done:
	if (nev != expect_ev) {
		printf("FAIL events: %d SOURCE_CHANGE, expected %d\n", nev, expect_ev);
		fails++;
	}
	printf("%s events %d (expected %d), LAST buffers %d, %d images\n", fails ? "FAIL" : "PASS", nev, expect_ev,
	       nlast, nfiles);
	ret = fails ? 1 : 0;
out:
	if (e.fd > 0) {
		ev_cap_stop(&e);
		close(e.fd);
	}
	return ret;
}

int main(int argc, char **argv)
{
	const char *dev = "/dev/video0", *outdir = NULL, *ext = "nv12";
	unsigned fmt = V4L2_PIX_FMT_NV12, sw = 0, sh = 0;
	int loops = 1, expect_fail = 0, rc = 0, c, events = 0;

	while ((c = getopt(argc, argv, "d:f:s:n:o:xEM")) != -1) {
		switch (c) {
		case 'd': dev = optarg; break;
		case 'f':
			if (!strcmp(optarg, "xrgb")) { fmt = V4L2_PIX_FMT_XBGR32; ext = "xrgb"; }
			else if (!strcmp(optarg, "rgb565")) { fmt = V4L2_PIX_FMT_RGB565; ext = "rgb565"; }
			else if (strcmp(optarg, "nv12")) { fprintf(stderr, "bad -f\n"); return 2; }
			break;
		case 's':
			if (sscanf(optarg, "%ux%u", &sw, &sh) != 2) { fprintf(stderr, "bad -s\n"); return 2; }
			break;
		case 'n': loops = atoi(optarg); break;
		case 'o': outdir = optarg; break;
		case 'x': expect_fail = 1; break;
		case 'E': events = 1; break;
		case 'M': out_mismatch = 1; break;
		default: return 2;
		}
	}
	if (optind >= argc || loops < 1) {
		fprintf(stderr, "usage: %s [-d dev] [-f nv12|xrgb|rgb565] [-s WxH] [-n loops] [-o outdir] [-x | -E | -M] img.jpg...\n", argv[0]);
		return 2;
	}
	if (events)
		return run_events(dev, argv + optind, argc - optind, fmt, ext, sw, sh, outdir);
	for (; optind < argc; optind++)
		rc |= decode(dev, argv[optind], fmt, ext, sw, sh, loops, outdir, expect_fail);
	return rc;
}
