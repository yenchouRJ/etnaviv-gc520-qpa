/*
 * t_canvas - T13: several Hantro JPEG decoder contexts write into ONE NV12 canvas (split screen, no compositing).
 *
 *   t_canvas [-d /dev/videoN] [-c /dev/dri/cardN] [-g CxR] [-r fps] [-n frames] [-o canvas.nv12] [-k] a.mjpg [b.mjpg ...]
 *
 *   The canvas is a CMA dumb buffer (panel size, NV12) shown on the primary plane once; it is never flipped.
 *   Every source gets its own context (own fd), imports the SAME canvas as DMABUF CAPTURE buffer and
 *   writes its picture, scaled by the PP, into its own cell of the CxR grid (S_SELECTION COMPOSE).
 *   Sources are raw MJPEG streams (concatenated JPEGs), played in a loop at fps (default: as fast as possible).
 *   -g CxR  grid, default 2x2 (sources fill it row by row; fewer sources leave cells black)
 *   -n N    frames per source (default 60)
 *   -o f    write the final canvas buffer (width x height rounded up to 16, Y then UV) to f
 *   -l      staged start: each context decodes its first frame before the next one is opened (a late
 *           context must not erase what the earlier ones already wrote)
 *   -k      no KMS: the canvas is a plain dumb buffer, nothing is shown (needs no display master)
 * Env HOLD=s keeps the picture on the panel for s seconds at the end.
 * Prints per-source decode time and the achieved frame rate.  Exit 0 when every job completed.
 * Run with the display stopped (killall weston) or -k.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <linux/videodev2.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>

#define MAXSRC 16
#define TMO_MS 3000

static double now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static int xioctl(int fd, unsigned long r, void *a)
{
	int e;

	do
		e = ioctl(fd, r, a);
	while (e < 0 && errno == EINTR);
	return e;
}

#define DIE(...) do { fprintf(stderr, __VA_ARGS__); fprintf(stderr, ": %s\n", strerror(errno)); exit(2); } while (0)

/* ---- JPEG stream: split a raw MJPEG file into frames --------------------------------------- */
struct frame { size_t off, len; };

static int jpeg_size(const unsigned char *b, size_t n, unsigned *w, unsigned *h)
{
	size_t i = 2;

	while (i + 9 <= n) {
		unsigned m;

		if (b[i] != 0xff) { i++; continue; }
		m = b[i + 1];
		if (m == 0xff) { i++; continue; }
		if (m == 0xd8 || m == 0x01 || (m >= 0xd0 && m <= 0xd7) || m == 0) { i += 2; continue; }
		if (m >= 0xc0 && m <= 0xcf && m != 0xc4 && m != 0xc8 && m != 0xcc) {
			*h = b[i + 5] << 8 | b[i + 6];
			*w = b[i + 7] << 8 | b[i + 8];
			return 0;
		}
		i += 2 + (b[i + 2] << 8 | b[i + 3]);
	}
	return -1;
}

struct src {
	const char *name;
	unsigned char *data;
	struct frame *fr;
	unsigned nfr, w, h;
	int fd;
	void *outp[2];
	struct v4l2_rect cell;
	double sum_ms, max_ms;
	unsigned done;
};

static void load(struct src *s, const char *path)
{
	FILE *f = fopen(path, "rb");
	size_t n, i, start = 0;
	long sz;

	if (!f)
		DIE("open %s", path);
	fseek(f, 0, SEEK_END);
	sz = ftell(f);
	fseek(f, 0, SEEK_SET);
	s->data = malloc(sz);
	n = fread(s->data, 1, sz, f);
	fclose(f);
	s->name = path;
	s->fr = calloc(n / 1000 + 16, sizeof(*s->fr));
	/* a frame ends at EOI (FFD9) that is followed by SOI (FFD8) or the end of the file */
	for (i = 2; i + 1 < n; i++) {
		if (s->data[i] == 0xff && s->data[i + 1] == 0xd9 &&
		    (i + 2 >= n || (i + 3 < n && s->data[i + 2] == 0xff && s->data[i + 3] == 0xd8))) {
			s->fr[s->nfr].off = start;
			s->fr[s->nfr].len = i + 2 - start;
			s->nfr++;
			start = i + 2;
			i++;
		}
	}
	if (!s->nfr || jpeg_size(s->data, n, &s->w, &s->h))
		DIE("%s: no JPEG frames", path);
}

/* ---- display: dumb NV12 canvas on the primary plane ---------------------------------------- */
struct canvas {
	int drm, prime_fd;
	uint32_t handle, pitch, w, h, bh, fb;   /* bh: buffer height, h rounded up to 16 */
	size_t size;
	uint8_t *map;
};

static void canvas_create(struct canvas *c, const char *card, int kms)
{
	struct drm_mode_create_dumb cd = { 0 };
	struct drm_mode_map_dumb md = { 0 };
	uint32_t conn_id = 0, crtc_id = 0;
	drmModeModeInfo mode = { 0 };

	c->drm = open(card, O_RDWR | O_CLOEXEC);
	if (c->drm < 0)
		DIE("open %s", card);
	if (kms) {
		drmModeRes *res = drmModeGetResources(c->drm);
		int i;

		if (!res)
			DIE("drmModeGetResources");
		for (i = 0; i < res->count_connectors && !conn_id; i++) {
			drmModeConnector *cn = drmModeGetConnector(c->drm, res->connectors[i]);

			if (cn && cn->connection == DRM_MODE_CONNECTED && cn->count_modes) {
				drmModeEncoder *en = drmModeGetEncoder(c->drm, cn->encoder_id ? cn->encoder_id : cn->encoders[0]);

				conn_id = cn->connector_id;
				mode = cn->modes[0];
				crtc_id = en ? en->crtc_id : 0;
				if (!crtc_id)
					crtc_id = res->crtcs[0];
				if (en)
					drmModeFreeEncoder(en);
			}
			if (cn)
				drmModeFreeConnector(cn);
		}
		drmModeFreeResources(res);
		if (!conn_id)
			DIE("no connected connector");
		c->w = mode.hdisplay;
		c->h = mode.vdisplay;
	} else {
		c->w = 1024;
		c->h = 600;
	}
	/*
	 * The buffer is as tall as the CAPTURE format the driver gives for the panel size: the
	 * picture height rounded up to the 16-line macroblock row (a source of exactly the panel
	 * size stays native and keeps the coded height).  KMS shows the top h lines.
	 * NV12 as one 8 bpp buffer of bh * 3/2 rows: contiguous Y then UV.
	 */
	c->bh = (c->h + 15) & ~15u;
	cd.width = c->w;
	cd.height = c->bh * 3 / 2;
	cd.bpp = 8;
	if (drmIoctl(c->drm, DRM_IOCTL_MODE_CREATE_DUMB, &cd))
		DIE("CREATE_DUMB");
	c->handle = cd.handle;
	c->pitch = cd.pitch;
	c->size = cd.size;
	if (c->pitch != c->w)
		DIE("dumb pitch %u != width %u", c->pitch, c->w);
	md.handle = c->handle;
	if (drmIoctl(c->drm, DRM_IOCTL_MODE_MAP_DUMB, &md))
		DIE("MAP_DUMB");
	c->map = mmap(NULL, c->size, PROT_READ | PROT_WRITE, MAP_SHARED, c->drm, md.offset);
	if (c->map == MAP_FAILED)
		DIE("mmap canvas");
	/* black: Y 16, CbCr 128 */
	memset(c->map, 16, (size_t)c->w * c->bh);
	memset(c->map + (size_t)c->w * c->bh, 128, c->size - (size_t)c->w * c->bh);
	if (drmPrimeHandleToFD(c->drm, c->handle, DRM_CLOEXEC | DRM_RDWR, &c->prime_fd))
		DIE("PrimeHandleToFD");
	if (kms) {
		uint32_t h[4] = { c->handle, c->handle }, p[4] = { c->pitch, c->pitch },
			 o[4] = { 0, c->pitch * c->bh };

		if (drmModeAddFB2(c->drm, c->w, c->bh, DRM_FORMAT_NV12, h, p, o, &c->fb, 0))
			DIE("AddFB2 NV12");
		if (drmModeSetCrtc(c->drm, crtc_id, c->fb, 0, 0, &conn_id, 1, &mode))
			DIE("SetCrtc (is weston still running?)");
	}
}

/* ---- one decoder context -------------------------------------------------------------------- */
static void src_open(struct src *s, const char *dev, const struct canvas *c)
{
	struct v4l2_format f = { 0 };
	struct v4l2_requestbuffers rb = { 0 };
	struct v4l2_event_subscription sub = { .type = V4L2_EVENT_SOURCE_CHANGE };
	struct v4l2_event ev;
	struct v4l2_buffer b = { 0 };
	struct v4l2_plane pl[1] = { 0 };
	struct v4l2_selection sel = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .target = V4L2_SEL_TGT_COMPOSE };
	int type, i;

	s->fd = open(dev, O_RDWR | O_NONBLOCK);
	if (s->fd < 0)
		DIE("open %s", dev);
	f.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	f.fmt.pix_mp.width = s->w;
	f.fmt.pix_mp.height = s->h;
	f.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_JPEG;
	f.fmt.pix_mp.num_planes = 1;
	f.fmt.pix_mp.plane_fmt[0].sizeimage = 1 << 20;
	if (xioctl(s->fd, VIDIOC_S_FMT, &f))
		DIE("S_FMT OUTPUT");
	if (xioctl(s->fd, VIDIOC_SUBSCRIBE_EVENT, &sub))
		DIE("SUBSCRIBE SOURCE_CHANGE (jpeg_srcchg=0?)");

	rb.count = 2;
	rb.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	rb.memory = V4L2_MEMORY_MMAP;
	if (xioctl(s->fd, VIDIOC_REQBUFS, &rb))
		DIE("REQBUFS OUTPUT");
	for (i = 0; i < 2; i++) {
		memset(&b, 0, sizeof(b));
		memset(pl, 0, sizeof(pl));
		b.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
		b.memory = V4L2_MEMORY_MMAP;
		b.index = i;
		b.m.planes = pl;
		b.length = 1;
		if (xioctl(s->fd, VIDIOC_QUERYBUF, &b))
			DIE("QUERYBUF OUTPUT");
		s->outp[i] = mmap(NULL, pl[0].length, PROT_READ | PROT_WRITE, MAP_SHARED, s->fd, pl[0].m.mem_offset);
		if (s->outp[i] == MAP_FAILED)
			DIE("mmap OUTPUT");
	}

	/* OUTPUT streams first (a queued buffer reaches the driver then); the first image
	 * produces the initial SOURCE_CHANGE, which tells that CAPTURE can be set up */
	type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	if (xioctl(s->fd, VIDIOC_STREAMON, &type))
		DIE("STREAMON OUTPUT");
	memcpy(s->outp[0], s->data + s->fr[0].off, s->fr[0].len);
	memset(&b, 0, sizeof(b));
	memset(pl, 0, sizeof(pl));
	b.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	b.memory = V4L2_MEMORY_MMAP;
	b.index = 0;
	b.m.planes = pl;
	b.length = 1;
	pl[0].bytesused = s->fr[0].len;
	if (xioctl(s->fd, VIDIOC_QBUF, &b))
		DIE("QBUF OUTPUT 0");
	/* poll() reports POLLERR while CAPTURE has no buffers: ask for the event directly */
	for (i = 0; i < TMO_MS; i++) {
		if (!xioctl(s->fd, VIDIOC_DQEVENT, &ev))
			break;
		usleep(1000);
	}
	if (i == TMO_MS || ev.type != V4L2_EVENT_SOURCE_CHANGE) {
		DIE("%s: no initial SOURCE_CHANGE (ev.type %u)", s->name, ev.type);
	}

	/* CAPTURE: the whole canvas is the buffer format, the cell is the COMPOSE rectangle */
	memset(&f, 0, sizeof(f));
	f.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	f.fmt.pix_mp.width = c->w;
	f.fmt.pix_mp.height = c->bh;
	f.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
	if (xioctl(s->fd, VIDIOC_S_FMT, &f))
		DIE("S_FMT CAPTURE");
	if (f.fmt.pix_mp.width != c->w || f.fmt.pix_mp.height != c->bh) {
		fprintf(stderr, "CAPTURE format %ux%u, wanted the canvas %ux%u\n", f.fmt.pix_mp.width,
			f.fmt.pix_mp.height, c->w, c->bh);
		exit(2);
	}
	sel.r = s->cell;
	if (xioctl(s->fd, VIDIOC_S_SELECTION, &sel))
		DIE("S_SELECTION COMPOSE %ux%u+%d+%d", s->cell.width, s->cell.height, s->cell.left, s->cell.top);
	if (sel.r.width != s->cell.width || sel.r.height != s->cell.height || sel.r.left != s->cell.left ||
	    sel.r.top != s->cell.top)
		fprintf(stderr, "%s: COMPOSE adjusted to %ux%u+%d+%d\n", s->name, sel.r.width, sel.r.height,
			sel.r.left, sel.r.top);
	s->cell = sel.r;

	memset(&rb, 0, sizeof(rb));
	rb.count = 1;
	rb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	rb.memory = V4L2_MEMORY_DMABUF;
	if (xioctl(s->fd, VIDIOC_REQBUFS, &rb))
		DIE("REQBUFS CAPTURE DMABUF");
}

static int qcap(struct src *s, const struct canvas *c)
{
	struct v4l2_buffer b = { 0 };
	struct v4l2_plane pl[1] = { 0 };

	b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	b.memory = V4L2_MEMORY_DMABUF;
	b.index = 0;
	b.m.planes = pl;
	b.length = 1;
	pl[0].m.fd = c->prime_fd;
	pl[0].length = c->size;
	return xioctl(s->fd, VIDIOC_QBUF, &b);
}

static int qout(struct src *s, unsigned idx, unsigned frame)
{
	struct v4l2_buffer b = { 0 };
	struct v4l2_plane pl[1] = { 0 };
	const struct frame *fr = &s->fr[frame % s->nfr];

	memcpy(s->outp[idx], s->data + fr->off, fr->len);
	b.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	b.memory = V4L2_MEMORY_MMAP;
	b.index = idx;
	b.m.planes = pl;
	b.length = 1;
	pl[0].bytesused = fr->len;
	return xioctl(s->fd, VIDIOC_QBUF, &b);
}

static int dq(struct src *s, int type, struct v4l2_buffer *b)
{
	struct v4l2_plane pl[1];
	struct pollfd p = { .fd = s->fd, .events = POLLIN | POLLOUT };

	memset(b, 0, sizeof(*b));
	memset(pl, 0, sizeof(pl));
	b->type = type;
	b->memory = type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE ? V4L2_MEMORY_DMABUF : V4L2_MEMORY_MMAP;
	b->m.planes = pl;
	b->length = 1;
	while (xioctl(s->fd, VIDIOC_DQBUF, b)) {
		if (errno != EAGAIN)
			return -1;
		if (poll(&p, 1, TMO_MS) <= 0)
			return -2;
	}
	return b->flags & V4L2_BUF_FLAG_ERROR ? -3 : 0;
}

/* decode frame n of one source into the canvas; 0 on success */
static int step(struct src *s, const struct canvas *c, unsigned n)
{
	struct v4l2_buffer b;
	double t1 = now_ms(), ms;
	int r;

	if (n && (qout(s, n & 1, n) || qcap(s, c)))
		DIE("%s: QBUF frame %u", s->name, n);
	r = dq(s, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, &b);
	if (r) {
		printf("FAIL %s frame %u: CAPTURE DQBUF %d (errno %d)\n", s->name, n, r, errno);
		return -1;
	}
	r = dq(s, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, &b);
	if (r) {
		printf("FAIL %s frame %u: OUTPUT DQBUF %d\n", s->name, n, r);
		return -1;
	}
	ms = now_ms() - t1;
	s->sum_ms += ms;
	if (ms > s->max_ms)
		s->max_ms = ms;
	s->done++;
	return 0;
}

int main(int argc, char **argv)
{
	const char *dev = "/dev/video0", *card = "/dev/dri/card0", *outf = NULL;
	unsigned gc = 2, gr = 2, frames = 60, nsrc = 0, n, i, fails = 0;
	double fps = 0;
	int kms = 1, o, staged = 0;
	struct canvas c = { 0 };
	struct src src[MAXSRC] = { 0 };
	double t0 = 0, tick, el;

	while ((o = getopt(argc, argv, "d:c:g:r:n:o:kl")) != -1) {
		switch (o) {
		case 'd': dev = optarg; break;
		case 'c': card = optarg; break;
		case 'g': if (sscanf(optarg, "%ux%u", &gc, &gr) != 2) return 2; break;
		case 'r': fps = atof(optarg); break;
		case 'n': frames = atoi(optarg); break;
		case 'o': outf = optarg; break;
		case 'k': kms = 0; break;
		case 'l': staged = 1; break;
		default: return 2;
		}
	}
	nsrc = argc - optind;
	if (!nsrc || nsrc > MAXSRC || nsrc > gc * gr) {
		fprintf(stderr, "usage: t_canvas [-g CxR] [-r fps] [-n frames] [-o f] [-k] a.mjpg ... (max C*R sources)\n");
		return 2;
	}
	canvas_create(&c, card, kms);
	printf("canvas %ux%u (buffer %ux%u) NV12 pitch %u size %zu, grid %ux%u, %u source(s)\n", c.w, c.h, c.w, c.bh, c.pitch, c.size, gc, gr, nsrc);

	/* every context: open, the canvas as the CAPTURE buffer, streaming (-l: and one frame) */
	for (i = 0; i < nsrc; i++) {
		unsigned cw = (c.w / gc) & ~7u, ch = (c.h / gr) & ~1u;

		load(&src[i], argv[optind + i]);
		src[i].cell.left = (i % gc) * cw;
		src[i].cell.top = (i / gc) * ch;
		src[i].cell.width = cw;
		src[i].cell.height = ch;
		src_open(&src[i], dev, &c);
		printf("src %u: %s %ux%u, %u frames -> cell %ux%u+%d+%d\n", i, src[i].name, src[i].w, src[i].h,
		       src[i].nfr, src[i].cell.width, src[i].cell.height, src[i].cell.left, src[i].cell.top);
		{
			int type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;

			if (qcap(&src[i], &c))
				DIE("QBUF CAPTURE canvas");
			if (xioctl(src[i].fd, VIDIOC_STREAMON, &type))
				DIE("STREAMON CAPTURE");
		}
		if (staged && step(&src[i], &c, 0)) {
			fails++;
			goto out;
		}
	}

	tick = fps > 0 ? 1000.0 / fps : 0;
	t0 = now_ms();
	/* frame 0 of every source is already queued on OUTPUT 0 */
	for (n = 0; n < frames; n++) {
		double due = t0 + n * tick;

		if (tick && now_ms() < due)
			usleep((due - now_ms()) * 1000);
		for (i = 0; i < nsrc; i++) {
			if (n == 0 && staged)
				continue;	/* frame 0 was decoded while starting */
			if (step(&src[i], &c, n)) {
				fails++;
				goto out;
			}
		}
	}
out:
	el = now_ms() - t0;
	for (i = 0; i < nsrc; i++)
		printf("src %u: %u frames, decode avg %.1f ms max %.1f ms\n", i, src[i].done,
		       src[i].done ? src[i].sum_ms / src[i].done : 0, src[i].max_ms);
	printf("elapsed %.0f ms, %.1f frames/s per source (%.1f total)\n", el, 1000.0 * src[0].done / el,
	       1000.0 * (nsrc * src[0].done) / el);
	if (outf) {
		FILE *f = fopen(outf, "wb");
		size_t sz = (size_t)c.w * c.bh * 3 / 2;

		if (!f || fwrite(c.map, 1, sz, f) != sz)
			DIE("write %s", outf);
		fclose(f);
	}
	if (kms && !fails && getenv("HOLD"))
		sleep(atoi(getenv("HOLD")));
	printf("%s\n", fails ? "t_canvas: FAIL" : "t_canvas: PASS");
	return fails ? 1 : 0;
}
