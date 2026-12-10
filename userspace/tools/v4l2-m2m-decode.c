// SPDX-License-Identifier: MIT
/*
 * v4l2-m2m-decode - minimal stateful V4L2 mem2mem decoder client
 *
 * ffmpeg's v4l2m2m backend has no P010 entry in libavcodec/v4l2_fmt.c, so a
 * 10-bit hardware decode cannot be exercised through ffmpeg at all.  This
 * client speaks the stateful decoder API directly and writes every decoded
 * frame as raw visible-geometry pixel data.
 *
 * Two properties of this device matter for the order of operations:
 *   - the driver takes one access unit per OUTPUT buffer (its NON_INPUT_DRIVEN
 *     path parses each queued buffer as one picture), so the stream is split;
 *   - CAPTURE is set up and streaming before OUTPUT starts.  A client that
 *     streams OUTPUT alone and waits for SOURCE_CHANGE before touching CAPTURE
 *     makes the driver park the stream ("waiting for the client to restart
 *     CAPTURE") and nothing is scheduled after the header pass.
 *
 * Usage:
 *   v4l2-m2m-decode DEV CODEC IN CAPFMT OUT.raw [CODED] [VISIBLE]
 *
 *   CODEC   : h264 | hevc | vp9
 *   IN      : Annex B elementary stream for h264/hevc, IVF for vp9
 *   CAPFMT  : p010 | nv12 | nv12m | mm21 | mt2t | mt2r
 *   CODED   : size announced on OUTPUT, WxH (default 1920x1080)
 *   VISIBLE : size written to OUT.raw, WxH (default: what the driver reports);
 *             rows are de-strided, so the file has the same shape ffmpeg's
 *             rawvideo output has for that size.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <linux/videodev2.h>

#define MAX_BUFS 24
#define MAX_AU 16384

struct au {
	size_t off;
	size_t len;
};

struct buffer {
	void *addr[VIDEO_MAX_PLANES];
	size_t len[VIDEO_MAX_PLANES];
};

static int xioctl(int fd, unsigned long req, void *arg)
{
	int r;

	do {
		r = ioctl(fd, req, arg);
	} while (r == -1 && errno == EINTR);
	return r;
}

struct codec {
	const char *name;
	uint32_t fourcc;
	int annexb;
};

static const struct codec codecs[] = {
	{ "h264", V4L2_PIX_FMT_H264, 1 },
	{ "hevc", V4L2_PIX_FMT_HEVC, 1 },
	{ "vp9",  V4L2_PIX_FMT_VP9,  0 },
};

#ifndef V4L2_PIX_FMT_MT2T
#define V4L2_PIX_FMT_MT2T v4l2_fourcc('M', 'T', '2', 'T')
#endif
#ifndef V4L2_PIX_FMT_MT2R
#define V4L2_PIX_FMT_MT2R v4l2_fourcc('M', 'T', '2', 'R')
#endif

static int pick_capture_fmt(const char *s, uint32_t *fourcc)
{
	if (!strcmp(s, "p010"))
		*fourcc = V4L2_PIX_FMT_P010;
	else if (!strcmp(s, "nv12"))
		*fourcc = V4L2_PIX_FMT_NV12;
	else if (!strcmp(s, "nv12m"))
		*fourcc = V4L2_PIX_FMT_NV12M;
	else if (!strcmp(s, "mm21"))
		*fourcc = V4L2_PIX_FMT_MM21;
	else if (!strcmp(s, "mt2t"))
		*fourcc = V4L2_PIX_FMT_MT2T;
	else if (!strcmp(s, "mt2r"))
		*fourcc = V4L2_PIX_FMT_MT2R;
	else
		return -1;
	return 0;
}

static int ten_bit(uint32_t f)
{
	return f == V4L2_PIX_FMT_P010 || f == V4L2_PIX_FMT_MT2T ||
	       f == V4L2_PIX_FMT_MT2R;
}

static void print_fourcc(uint32_t f, char *buf)
{
	buf[0] = f;
	buf[1] = f >> 8;
	buf[2] = f >> 16;
	buf[3] = f >> 24;
	buf[4] = 0;
}

/* Split an Annex B stream into access units.  Each unit keeps its leading
 * start code: the driver's bitstream guard rejects a buffer that does not open
 * with one.
 */
static int split_annexb(const unsigned char *p, size_t n, int hevc,
			struct au *au, int max)
{
	size_t i = 0, au_start = 0;
	int count = 0, au_has_vcl = 0;

	while (i + 3 <= n) {
		size_t sc_len, nal;

		if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) {
			sc_len = 3;
		} else if (i + 4 <= n && p[i] == 0 && p[i + 1] == 0 &&
			   p[i + 2] == 0 && p[i + 3] == 1) {
			sc_len = 4;
		} else {
			i++;
			continue;
		}

		/* Decide on the head of the NAL this start code opens: the
		 * previous NAL is already inside the current access unit, and the
		 * last NAL of the stream has no following start code to be
		 * examined from.
		 */
		nal = i + sc_len;
		if (nal + 3 <= n) {
			unsigned int type, first;
			int picture_start;

			if (hevc) {
				type = (p[nal] >> 1) & 0x3f;
				first = (p[nal + 2] >> 7) & 1;
				picture_start = type < 32 && first;
			} else {
				type = p[nal] & 0x1f;
				first = (p[nal + 1] >> 7) & 1;
				picture_start = type >= 1 && type <= 5 && first;
			}

			if (picture_start && au_has_vcl) {
				if (count < max) {
					au[count].off = au_start;
					au[count].len = i - au_start;
					count++;
				}
				au_start = i;
				au_has_vcl = 0;
			}
			if (picture_start)
				au_has_vcl = 1;
		}

		i = nal;
	}

	if (count < max) {
		au[count].off = au_start;
		au[count].len = n - au_start;
		count++;
	}
	return count;
}

/* IVF: 32-byte file header, then (size, pts) 12-byte frame headers. */
static int split_ivf(const unsigned char *p, size_t n, struct au *au, int max)
{
	size_t i = 32;
	int count = 0;

	while (i + 12 <= n && count < max) {
		uint32_t sz = p[i] | (p[i + 1] << 8) | (p[i + 2] << 16) |
			      ((uint32_t)p[i + 3] << 24);

		i += 12;
		if (!sz || i + sz > n)
			break;
		au[count].off = i;
		au[count].len = sz;
		count++;
		i += sz;
	}
	return count;
}

/* The driver reports the padded geometry (height rounded up to the firmware's
 * row alignment), so the chroma plane starts at pad_h rows, not vis_h.
 */
static int write_linear(FILE *out, const void *base, uint32_t fourcc,
			unsigned int vis_w, unsigned int vis_h,
			unsigned int pad_h, unsigned int bpl)
{
	unsigned int sample = ten_bit(fourcc) ? 2 : 1;
	unsigned int row_bytes = vis_w * sample;
	const unsigned char *src = base;
	unsigned int y;

	for (y = 0; y < vis_h; y++)
		if (fwrite(src + (size_t)y * bpl, 1, row_bytes, out) != row_bytes)
			return -1;
	for (y = 0; y < vis_h / 2; y++)
		if (fwrite(src + (size_t)(pad_h + y) * bpl, 1, row_bytes, out) !=
		    row_bytes)
			return -1;
	return 0;
}

static int write_planar(FILE *out, const struct buffer *buf,
			const struct v4l2_plane *planes, uint32_t fourcc,
			unsigned int vis_w, unsigned int vis_h,
			unsigned int pad_h)
{
	unsigned int sample = ten_bit(fourcc) ? 2 : 1;
	unsigned int row_bytes = vis_w * sample;
	unsigned int bpl_y = planes[0].length / pad_h;
	unsigned int bpl_uv = planes[1].length / (vis_h / 2);
	const unsigned char *y = buf->addr[0];
	const unsigned char *uv = buf->addr[1];
	unsigned int r;

	for (r = 0; r < vis_h; r++)
		if (fwrite(y + (size_t)r * bpl_y, 1, row_bytes, out) != row_bytes)
			return -1;
	for (r = 0; r < vis_h / 2; r++)
		if (fwrite(uv + (size_t)r * bpl_uv, 1, row_bytes, out) != row_bytes)
			return -1;
	return 0;
}

int main(int argc, char **argv)
{
	const char *dev, *cname, *inpath, *capname, *outpath;
	struct v4l2_format ofmt, cfmt;
	struct v4l2_requestbuffers rb;
	struct v4l2_buffer b;
	struct v4l2_plane planes[VIDEO_MAX_PLANES];
	struct v4l2_event_subscription sub = { .type = V4L2_EVENT_SOURCE_CHANGE };
	struct buffer obuf[MAX_BUFS], cbuf[MAX_BUFS];
	struct au *au = NULL;
	enum v4l2_buf_type ot = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	enum v4l2_buf_type ct = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	const struct codec *codec = NULL;
	uint32_t want_cap = 0, cap_fourcc = 0;
	unsigned int on = 6, cn = 16, nplanes_out = 1, nplanes_cap = 1;
	unsigned int w = 1920, h = 1080, vis_w = 0, vis_h = 0, bpl = 0;
	unsigned int pad_w = 0, pad_h = 0;
	unsigned char *stream = NULL;
	size_t total;
	int naus = 0, next_au = 0, frames = 0, i, p;
	int cap_started = 0, out_started = 0, done = 0, ret = 1, stop_sent = 0;
	int fd = -1;
	FILE *out = NULL;
	char fc[5];

	if (argc < 6) {
		fprintf(stderr,
			"usage: %s DEV CODEC IN CAPFMT OUT.raw [CODED] [VISIBLE]\n",
			argv[0]);
		return 2;
	}
	dev = argv[1];
	cname = argv[2];
	inpath = argv[3];
	capname = argv[4];
	outpath = argv[5];

	for (i = 0; i < (int)(sizeof(codecs) / sizeof(codecs[0])); i++)
		if (!strcmp(cname, codecs[i].name))
			codec = &codecs[i];
	if (!codec || pick_capture_fmt(capname, &want_cap)) {
		fprintf(stderr, "bad codec/format: %s %s\n", cname, capname);
		return 2;
	}
	if ((argc > 6 && sscanf(argv[6], "%ux%u", &w, &h) != 2) ||
	    (argc > 7 && sscanf(argv[7], "%ux%u", &vis_w, &vis_h) != 2)) {
		fprintf(stderr, "bad size\n");
		return 2;
	}

	{
		int fin = open(inpath, O_RDONLY);
		struct stat st;

		if (fin < 0 || fstat(fin, &st) < 0) {
			perror(inpath);
			return 1;
		}
		total = st.st_size;
		stream = malloc(total ?: 1);
		if (!stream || read(fin, stream, total) != (ssize_t)total) {
			perror("read");
			close(fin);
			return 1;
		}
		close(fin);
	}

	memset(obuf, 0, sizeof(obuf));
	memset(cbuf, 0, sizeof(cbuf));
	au = calloc(MAX_AU, sizeof(*au));
	naus = codec->annexb ? split_annexb(stream, total, !strcmp(cname, "hevc"),
					    au, MAX_AU)
			     : split_ivf(stream, total, au, MAX_AU);
	fprintf(stderr, "%s: %zu bytes, %d access units\n", inpath, total, naus);
	if (!naus)
		goto out;

	out = fopen(outpath, "wb");
	if (!out) {
		perror(outpath);
		goto out;
	}
	fd = open(dev, O_RDWR | O_NONBLOCK);
	if (fd < 0) {
		perror(dev);
		goto out;
	}

	/* OUTPUT: coded format. */
	memset(&ofmt, 0, sizeof(ofmt));
	ofmt.type = ot;
	ofmt.fmt.pix_mp.width = w;
	ofmt.fmt.pix_mp.height = h;
	ofmt.fmt.pix_mp.pixelformat = codec->fourcc;
	ofmt.fmt.pix_mp.num_planes = 1;
	if (xioctl(fd, VIDIOC_S_FMT, &ofmt) < 0) {
		perror("S_FMT OUTPUT");
		goto out;
	}
	nplanes_out = ofmt.fmt.pix_mp.num_planes ?: 1;
	print_fourcc(codec->fourcc, fc);
	fprintf(stderr, "output: %ux%u fourcc=%s slot=%u\n",
		ofmt.fmt.pix_mp.width, ofmt.fmt.pix_mp.height, fc,
		ofmt.fmt.pix_mp.plane_fmt[0].sizeimage);

	memset(&rb, 0, sizeof(rb));
	rb.count = on;
	rb.type = ot;
	rb.memory = V4L2_MEMORY_MMAP;
	if (xioctl(fd, VIDIOC_REQBUFS, &rb) < 0) {
		perror("REQBUFS OUTPUT");
		goto out;
	}
	on = rb.count;
	for (i = 0; i < (int)on; i++) {
		memset(&b, 0, sizeof(b));
		memset(planes, 0, sizeof(planes));
		b.type = ot;
		b.memory = V4L2_MEMORY_MMAP;
		b.index = i;
		b.m.planes = planes;
		b.length = nplanes_out;
		if (xioctl(fd, VIDIOC_QUERYBUF, &b) < 0) {
			perror("QUERYBUF OUTPUT");
			goto out;
		}
		for (p = 0; p < (int)nplanes_out; p++) {
			obuf[i].len[p] = planes[p].length;
			obuf[i].addr[p] = mmap(NULL, planes[p].length,
					       PROT_READ | PROT_WRITE, MAP_SHARED,
					       fd, planes[p].m.mem_offset);
			if (obuf[i].addr[p] == MAP_FAILED) {
				perror("mmap OUTPUT");
				goto out;
			}
		}
	}

	/* CAPTURE: negotiated and streaming before OUTPUT starts. */
	memset(&cfmt, 0, sizeof(cfmt));
	cfmt.type = ct;
	cfmt.fmt.pix_mp.pixelformat = want_cap;
	cfmt.fmt.pix_mp.width = w;
	cfmt.fmt.pix_mp.height = h;
	cfmt.fmt.pix_mp.num_planes = 1;
	if (xioctl(fd, VIDIOC_S_FMT, &cfmt) < 0) {
		perror("S_FMT CAPTURE");
		goto out;
	}
	if (!vis_w || !vis_h) {
		vis_w = cfmt.fmt.pix_mp.width;
		vis_h = cfmt.fmt.pix_mp.height;
	}
	cap_fourcc = cfmt.fmt.pix_mp.pixelformat;
	bpl = cfmt.fmt.pix_mp.plane_fmt[0].bytesperline;
	nplanes_cap = cfmt.fmt.pix_mp.num_planes ?: 1;
	pad_w = cfmt.fmt.pix_mp.width;
	pad_h = cfmt.fmt.pix_mp.height;
	print_fourcc(cap_fourcc, fc);
	fprintf(stderr, "capture: %ux%u fourcc=%s bpl=%u out=%ux%u planes=%u\n",
		cfmt.fmt.pix_mp.width, cfmt.fmt.pix_mp.height, fc, bpl, vis_w,
		vis_h, nplanes_cap);

	memset(&rb, 0, sizeof(rb));
	rb.count = cn;
	rb.type = ct;
	rb.memory = V4L2_MEMORY_MMAP;
	if (xioctl(fd, VIDIOC_REQBUFS, &rb) < 0) {
		perror("REQBUFS CAPTURE");
		goto out;
	}
	cn = rb.count;
	for (i = 0; i < (int)cn; i++) {
		memset(&b, 0, sizeof(b));
		memset(planes, 0, sizeof(planes));
		b.type = ct;
		b.memory = V4L2_MEMORY_MMAP;
		b.index = i;
		b.m.planes = planes;
		b.length = nplanes_cap;
		if (xioctl(fd, VIDIOC_QUERYBUF, &b) < 0) {
			perror("QUERYBUF CAPTURE");
			goto out;
		}
		for (p = 0; p < (int)nplanes_cap; p++) {
			cbuf[i].len[p] = planes[p].length;
			cbuf[i].addr[p] = mmap(NULL, planes[p].length,
					       PROT_READ | PROT_WRITE, MAP_SHARED,
					       fd, planes[p].m.mem_offset);
			if (cbuf[i].addr[p] == MAP_FAILED) {
				perror("mmap CAPTURE");
				goto out;
			}
			planes[p].length = cbuf[i].len[p];
		}
		if (xioctl(fd, VIDIOC_QBUF, &b) < 0) {
			perror("QBUF CAPTURE");
			goto out;
		}
	}
	if (xioctl(fd, VIDIOC_STREAMON, &ct) < 0) {
		perror("STREAMON CAPTURE");
		goto out;
	}
	cap_started = 1;

	if (xioctl(fd, VIDIOC_SUBSCRIBE_EVENT, &sub) < 0) {
		perror("SUBSCRIBE_EVENT");
		goto out;
	}

	/* First access units, then OUTPUT starts. */
	for (i = 0; i < (int)on && next_au < naus; i++, next_au++) {
		size_t n = au[next_au].len;

		if (n > obuf[i].len[0]) {
			fprintf(stderr, "au %d too big: %zu > %zu\n", next_au, n,
				obuf[i].len[0]);
			goto out;
		}
		memcpy(obuf[i].addr[0], stream + au[next_au].off, n);
		memset(&b, 0, sizeof(b));
		memset(planes, 0, sizeof(planes));
		b.type = ot;
		b.memory = V4L2_MEMORY_MMAP;
		b.index = i;
		b.m.planes = planes;
		b.length = nplanes_out;
		for (p = 0; p < (int)nplanes_out; p++)
			planes[p].length = obuf[i].len[p];
		planes[0].bytesused = n;
		if (xioctl(fd, VIDIOC_QBUF, &b) < 0) {
			fprintf(stderr, "QBUF OUTPUT[%d] au=%d len=%zu: %s\n", i,
				next_au, n, strerror(errno));
			goto out;
		}
	}
	if (xioctl(fd, VIDIOC_STREAMON, &ot) < 0) {
		perror("STREAMON OUTPUT");
		goto out;
	}
	out_started = 1;

	while (!done) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN | POLLPRI };
		int pr = poll(&pfd, 1, 5000);

		if (pr < 0) {
			if (errno == EINTR)
				continue;
			perror("poll");
			break;
		}
		if (pr == 0) {
			fprintf(stderr, "poll timeout: frames=%d aus=%d/%d\n",
				frames, next_au, naus);
			break;
		}
		if (pfd.revents & POLLERR) {
			fprintf(stderr, "queue error: frames=%d aus=%d/%d\n",
				frames, next_au, naus);
			break;
		}

		if (pfd.revents & POLLPRI) {
			struct v4l2_event ev;

			memset(&ev, 0, sizeof(ev));
			if (xioctl(fd, VIDIOC_DQEVENT, &ev) == 0 &&
			    ev.type == V4L2_EVENT_SOURCE_CHANGE &&
			    (ev.u.src_change.changes & V4L2_EVENT_SRC_CH_RESOLUTION)) {
				struct v4l2_format now;

				memset(&now, 0, sizeof(now));
				now.type = ct;
				if (xioctl(fd, VIDIOC_G_FMT, &now) < 0)
					goto loop_done;
				print_fourcc(now.fmt.pix_mp.pixelformat, fc);
				fprintf(stderr,
					"source change: driver %ux%u fourcc=%s bpl=%u sizeimage=%u\n",
					now.fmt.pix_mp.width, now.fmt.pix_mp.height,
					fc, now.fmt.pix_mp.plane_fmt[0].bytesperline,
					now.fmt.pix_mp.plane_fmt[0].sizeimage);
				if (now.fmt.pix_mp.width != pad_w ||
				    now.fmt.pix_mp.height != pad_h ||
				    now.fmt.pix_mp.pixelformat != cap_fourcc) {
					/* Stateful spec: stop CAPTURE, renegotiate,
					 * restart.  The old buffers are too small
					 * for the geometry the firmware reported.
					 */
					xioctl(fd, VIDIOC_STREAMOFF, &ct);
					cap_started = 0;
					for (i = 0; i < (int)cn; i++)
						for (p = 0; p < VIDEO_MAX_PLANES; p++)
							if (cbuf[i].addr[p])
								munmap(cbuf[i].addr[p],
								       cbuf[i].len[p]);
					memset(&rb, 0, sizeof(rb));
					rb.type = ct;
					rb.memory = V4L2_MEMORY_MMAP;
					if (xioctl(fd, VIDIOC_REQBUFS, &rb) < 0) {
						perror("REQBUFS CAPTURE free");
						goto loop_done;
					}
					memset(&cfmt, 0, sizeof(cfmt));
					cfmt.type = ct;
					cfmt.fmt.pix_mp.pixelformat = want_cap;
					cfmt.fmt.pix_mp.width = now.fmt.pix_mp.width;
					cfmt.fmt.pix_mp.height = now.fmt.pix_mp.height;
					cfmt.fmt.pix_mp.num_planes = 1;
					if (xioctl(fd, VIDIOC_S_FMT, &cfmt) < 0) {
						perror("S_FMT CAPTURE restart");
						goto loop_done;
					}
					cap_fourcc = cfmt.fmt.pix_mp.pixelformat;
					bpl = cfmt.fmt.pix_mp.plane_fmt[0].bytesperline;
					nplanes_cap = cfmt.fmt.pix_mp.num_planes ?: 1;
					pad_w = cfmt.fmt.pix_mp.width;
					pad_h = cfmt.fmt.pix_mp.height;
					if (!vis_w || !vis_h) {
						vis_w = pad_w;
						vis_h = pad_h;
					}
					print_fourcc(cap_fourcc, fc);
					fprintf(stderr,
						"capture restart: %ux%u fourcc=%s bpl=%u planes=%u\n",
						pad_w, pad_h, fc, bpl, nplanes_cap);
					memset(&rb, 0, sizeof(rb));
					rb.count = cn;
					rb.type = ct;
					rb.memory = V4L2_MEMORY_MMAP;
					if (xioctl(fd, VIDIOC_REQBUFS, &rb) < 0) {
						perror("REQBUFS CAPTURE restart");
						goto loop_done;
					}
					cn = rb.count;
					for (i = 0; i < (int)cn; i++) {
						memset(&b, 0, sizeof(b));
						memset(planes, 0, sizeof(planes));
						b.type = ct;
						b.memory = V4L2_MEMORY_MMAP;
						b.index = i;
						b.m.planes = planes;
						b.length = nplanes_cap;
						if (xioctl(fd, VIDIOC_QUERYBUF, &b) < 0) {
							perror("QUERYBUF CAPTURE restart");
							goto loop_done;
						}
						for (p = 0; p < (int)nplanes_cap; p++) {
							cbuf[i].len[p] = planes[p].length;
							cbuf[i].addr[p] = mmap(NULL,
								planes[p].length,
								PROT_READ | PROT_WRITE,
								MAP_SHARED, fd,
								planes[p].m.mem_offset);
							if (cbuf[i].addr[p] == MAP_FAILED) {
								perror("mmap CAPTURE restart");
								goto loop_done;
							}
							planes[p].length = cbuf[i].len[p];
						}
						if (xioctl(fd, VIDIOC_QBUF, &b) < 0) {
							perror("QBUF CAPTURE restart");
							goto loop_done;
						}
					}
					if (xioctl(fd, VIDIOC_STREAMON, &ct) < 0) {
						perror("STREAMON CAPTURE restart");
						goto loop_done;
					}
					cap_started = 1;
				}
			}
		}

		if (pfd.revents & POLLIN) {
			int progressed = 0;

			/* Dequeue whatever the driver finished on either queue. */
			for (;;) {
				memset(&b, 0, sizeof(b));
				memset(planes, 0, sizeof(planes));
				b.type = ct;
				b.memory = V4L2_MEMORY_MMAP;
				b.m.planes = planes;
				b.length = nplanes_cap;
				if (xioctl(fd, VIDIOC_DQBUF, &b) < 0)
					break;
				progressed = 1;
				if (b.flags & V4L2_BUF_FLAG_LAST)
					done = 1;
				if (b.flags & V4L2_BUF_FLAG_ERROR)
					fprintf(stderr, "buffer error on frame %d\n",
						frames);
				if (planes[0].bytesused) {
					int rc = (nplanes_cap == 1) ?
						write_linear(out, cbuf[b.index].addr[0],
							     cap_fourcc, vis_w, vis_h,
							     pad_h, bpl) :
						write_planar(out, &cbuf[b.index], planes,
							     cap_fourcc, vis_w, vis_h,
							     pad_h);

					if (rc < 0) {
						perror("fwrite");
						goto loop_done;
					}
					frames++;
				}
				if (xioctl(fd, VIDIOC_QBUF, &b) < 0) {
					perror("QBUF CAPTURE recycle");
					goto loop_done;
				}
			}

			for (;;) {
				memset(&b, 0, sizeof(b));
				memset(planes, 0, sizeof(planes));
				b.type = ot;
				b.memory = V4L2_MEMORY_MMAP;
				b.m.planes = planes;
				b.length = nplanes_out;
				if (xioctl(fd, VIDIOC_DQBUF, &b) < 0)
					break;
				progressed = 1;
				if (next_au < naus) {
					size_t n = au[next_au].len;
					int idx = b.index;

					memcpy(obuf[idx].addr[0],
					       stream + au[next_au].off, n);
					memset(&b, 0, sizeof(b));
					memset(planes, 0, sizeof(planes));
					b.type = ot;
					b.memory = V4L2_MEMORY_MMAP;
					b.index = idx;
					b.m.planes = planes;
					b.length = nplanes_out;
					for (p = 0; p < (int)nplanes_out; p++)
						planes[p].length = obuf[idx].len[p];
					planes[0].bytesused = n;
					next_au++;
					if (xioctl(fd, VIDIOC_QBUF, &b) < 0) {
						perror("QBUF OUTPUT refill");
						goto loop_done;
					}
				} else if (!stop_sent) {
					struct v4l2_decoder_cmd cmd;

					memset(&cmd, 0, sizeof(cmd));
					cmd.cmd = V4L2_DEC_CMD_STOP;
					stop_sent = 1;
					if (xioctl(fd, VIDIOC_DECODER_CMD, &cmd) < 0) {
						perror("DECODER_CMD STOP");
						goto loop_done;
					}
				}
			}

			if (!progressed && !done) {
				fprintf(stderr,
					"no progress: frames=%d aus=%d/%d\n",
					frames, next_au, naus);
				break;
			}
		}
	}

loop_done:
	if (out_started)
		xioctl(fd, VIDIOC_STREAMOFF, &ot);
	if (cap_started)
		xioctl(fd, VIDIOC_STREAMOFF, &ct);
	fprintf(stderr, "frames=%d of %d access units\n", frames, naus);
	ret = frames ? 0 : 1;
out:
	if (fd >= 0)
		close(fd);
	if (out)
		fclose(out);
	free(au);
	free(stream);
	return ret;
}
