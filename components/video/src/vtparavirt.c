/*
 * vtparavirt.c (2026-12-18): VideoToolbox's paravirtualized decoders, answered inside the process, by FFmpeg.
 *
 * iOS 27's VideoToolbox carries the guest half of the video codecs Apple's virtual machines offer
 * (ParavirtualizedVideoDecoder_*): once VTParavirtualizationIsRunningInGuest says yes, it asks the host for its decoder
 * list and registers each entry as "paravirtualized:<ID>" at the rating the host gives (400, above every other decoder),
 * reporting it as a hardware decoder. Its transport is VideoToolboxParavirtualizationSupport.framework, four functions:
 *   VTParavirtualizationGuestSupportSetUpWithHandlers(alloc, deliver, release)   0 = a host is there
 *       alloc(capacity, &object, &bytes): a container for one message from the host; deliver(object, length) hands it to
 *       VideoToolbox; release(object) lets it go (the framework's own queue-drain loop, read from the 24A437 dyld cache)
 *   VTParavirtualizationGuestSupportRegisterGuestUUID(uuid) / DeregisterGuestUUID(uuid)
 *   VTParavirtualizationGuestSupportSendRawMessageToHost(segments, count, surfaces, surfaceCount)
 *       segments = { pointer, length } pairs making one message; surfaces = IOSurfaceRefs that go with it
 * Here those four are taken over (their first instructions patched), and the host is this library, in the same process: what UniXNU's QcomIris does in its
 * kernel (VtHost.cpp, BSD-2-Clause-Patent, for its iris VPU) -- the message set and its parameters are taken from there:
 *   decs   the decoder list (,dec a property list, ,ver 6)        +dec  an instance (,err ,ver ,hin)
 *   dset dmul  taken          dsup/dcop  UsingHardwareAcceleratedVideoDecoder, true
 *   dsta   the format (,fds a QuickTime ImageDescription with avcC/hvcC): FFmpeg opened; Dpba (the pixel buffers to make) sent
 *   dfrm   a frame (,frm its ID, ,sbf a sample buffer whose sdat atom is the length-prefixed sample, ,dfl bit 0 = asynchronous)
 *   dfin   every frame given so far out, then answered        dinv  the session ended       -dec  the instance gone
 *   Dbuf   ours: a pixel buffer for a frame (the guest's reply carries its UUID and its IOSurface)
 *   Demt   ours: the frame, decoded into that pixel buffer (,inf bit 1 = dropped)
 * Decoding runs on a thread of each session's: the guest holds its lock across a send, and a Dbuf must be answered
 * through another send, so nothing the guest must answer is waited for on its own thread.
 * The wire format and message set follow UniXNU's QcomIris/kernel/VtWire.h and VtHost.cpp (SPDX-License-Identifier:
 * BSD-2-Clause-Patent; github.com/UniXNU/UniXNU).
 * Off with /private/var/tmp/vtpv-off (VideoToolbox then keeps its own decoders and ours registered by videodec.c).
 * Log: "hakios: video: paravirtual ..." on /dev/console.
 */
#include <Block.h>
#include <dlfcn.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <ptrauth.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurfaceRef.h>
#include <dispatch/dispatch.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/pixdesc.h>

void vtpv_say(const char *format, ...) __attribute__((format(printf, 1, 2)));   /* videodec.c's console line */

/* ---- the wire format (big endian; VtHost.cpp / VtWire.h) */
#define CC(a, b, c, d) ((uint32_t)(uint8_t)(a) << 24 | (uint32_t)(uint8_t)(b) << 16 | (uint32_t)(uint8_t)(c) << 8 | (uint8_t)(d))
enum { FLAG_REQUEST = 1, FLAG_HOST_REQUEST = 2, FLAG_REPLY = 4, FLAG_GUEST_REPLY = 8 };
#define HEADER_BYTES 48

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static uint64_t be64(const uint8_t *p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static void put64(uint8_t *p, uint64_t v) { put32(p, (uint32_t)(v >> 32)); put32(p + 4, (uint32_t)v); }

struct atom { uint32_t type; const uint8_t *body; uint32_t size; };

static bool
next_atom(const uint8_t **at, const uint8_t *end, struct atom *a)
{
	if (end - *at < 8) {
		return false;
	}
	uint32_t size = be32(*at);
	if (size < 8 || size > (uint64_t)(end - *at)) {
		return false;
	}
	a->type = be32(*at + 4);
	a->body = *at + 8;
	a->size = size - 8;
	*at += size;
	return true;
}

static bool
find_atom(const uint8_t *body, uint32_t size, uint32_t type, struct atom *out)
{
	const uint8_t *at = body, *end = body + size;
	struct atom a;

	while (next_atom(&at, end, &a)) {
		if (a.type == type) {
			*out = a;
			return true;
		}
	}
	return false;
}

struct header { uint32_t type, flags; uint8_t uuid[16]; uint64_t request; };

static bool
read_header(const uint8_t *m, uint32_t n, struct header *h)
{
	if (n < HEADER_BYTES || be32(m) != HEADER_BYTES || be32(m + 4) != CC('v', 't', 'p', 'v')) {
		return false;
	}
	h->type = be32(m + 8);
	h->flags = be32(m + 12);
	memcpy(h->uuid, m + 16, 16);
	h->request = be64(m + 32);
	return true;
}

/* a parameter: (key, type) and its value */
static bool
param(const uint8_t *m, uint32_t n, uint32_t key, uint32_t *type, const uint8_t **value, uint32_t *size)
{
	const uint8_t *at = m, *end = m + n;
	struct atom a;

	while (next_atom(&at, end, &a)) {
		if (a.type != CC('p', 'a', 'r', 'a') || a.size < 8 || be32(a.body) != key) {
			continue;
		}
		*type = be32(a.body + 4);
		*value = a.body + 8;
		*size = a.size - 8;
		return true;
	}
	return false;
}

static bool
param_s64(const uint8_t *m, uint32_t n, uint32_t key, int64_t *v)
{
	uint32_t type, size;
	const uint8_t *value;

	if (!param(m, n, key, &type, &value, &size) || type != CC('=', 's', '6', '4') || size < 8) {
		return false;
	}
	*v = (int64_t)be64(value);
	return true;
}

static bool
param_s32(const uint8_t *m, uint32_t n, uint32_t key, int32_t *v)
{
	uint32_t type, size;
	const uint8_t *value;

	if (!param(m, n, key, &type, &value, &size) || (type != CC('=', 's', '3', '2') && type != CC('=', 'u', '3', '2')) || size < 4) {
		return false;
	}
	*v = (int32_t)be32(value);
	return true;
}

/* a message being written */
struct writer { uint8_t *bytes; uint32_t length, capacity; bool failed; };

static void
w_bytes(struct writer *w, const void *src, uint32_t n)
{
	if (w->failed) {
		return;
	}
	if (w->length + n > w->capacity) {
		uint32_t capacity = (w->length + n) * 2 + 256;
		uint8_t *grown = realloc(w->bytes, capacity);

		if (grown == NULL) {
			w->failed = true;
			return;
		}
		w->bytes = grown;
		w->capacity = capacity;
	}
	memcpy(w->bytes + w->length, src, n);
	w->length += n;
}

static void
w_header(struct writer *w, uint32_t type, uint32_t flags, const uint8_t uuid[16], uint64_t request)
{
	uint8_t h[HEADER_BYTES] = { 0 };

	put32(h, HEADER_BYTES);
	put32(h + 4, CC('v', 't', 'p', 'v'));
	put32(h + 8, type);
	put32(h + 12, flags);
	memcpy(h + 16, uuid, 16);
	put64(h + 32, request);
	w_bytes(w, h, HEADER_BYTES);
}

static void
w_para(struct writer *w, uint32_t key, uint32_t type, const void *value, uint32_t n)
{
	uint8_t prefix[16];

	put32(prefix, 16 + n);
	put32(prefix + 4, CC('p', 'a', 'r', 'a'));
	put32(prefix + 8, key);
	put32(prefix + 12, type);
	w_bytes(w, prefix, 16);
	w_bytes(w, value, n);
}

static void w_s32(struct writer *w, uint32_t key, int32_t v) { uint8_t b[4]; put32(b, (uint32_t)v); w_para(w, key, CC('=', 's', '3', '2'), b, 4); }
static void w_u32(struct writer *w, uint32_t key, uint32_t v) { uint8_t b[4]; put32(b, v); w_para(w, key, CC('=', 'u', '3', '2'), b, 4); }
static void w_s64(struct writer *w, uint32_t key, int64_t v) { uint8_t b[8]; put64(b, (uint64_t)v); w_para(w, key, CC('=', 's', '6', '4'), b, 8); }
static void w_uuid(struct writer *w, uint32_t key, const uint8_t u[16]) { w_para(w, key, CC('=', 'u', 'u', 'i'), u, 16); }

/* a property list parameter, as a binary property list */
static void
w_plist(struct writer *w, uint32_t key, CFPropertyListRef plist)
{
	CFDataRef data = plist != NULL ? CFPropertyListCreateData(NULL, plist, kCFPropertyListBinaryFormat_v1_0, 0, NULL) : NULL;

	if (data == NULL) {
		w->failed = true;
		return;
	}
	w_para(w, key, CC('=', 'p', 'l', 's'), CFDataGetBytePtr(data), (uint32_t)CFDataGetLength(data));
	CFRelease(data);
}

/* ---- the guest's side: its handlers, and the queue messages go to it on */
typedef int (^alloc_block)(size_t capacity, void **object, void **bytes);   /* (size_t: the framework passes 16384 in x0) */
typedef int (^deliver_block)(void *object, size_t length);
typedef void (^release_block)(void *object);

static alloc_block guest_alloc;
static deliver_block guest_deliver;
static release_block guest_release;
static dispatch_queue_t to_guest_queue;
static uint64_t sent_count, dropped_count;

/* the message written, to the guest -- always from the queue, never on the thread of the guest's own send */
static void
send_to_guest(struct writer *w)
{
	if (w->failed || guest_alloc == NULL) {
		free(w->bytes);
		w->bytes = NULL;
		return;
	}
	uint8_t *bytes = w->bytes;
	uint32_t length = w->length;

	w->bytes = NULL;
	dispatch_async(to_guest_queue, ^{
		void *object = NULL, *room = NULL;

		if (guest_alloc(length > 16384 ? (size_t)length : 16384, &object, &room) == 0 && room != NULL) {
			memcpy(room, bytes, length);
			guest_deliver(object, length);
			sent_count++;
		} else {
			dropped_count++;
		}
		if (object != NULL) {
			guest_release(object);
		}
		free(bytes);
	});
}

static void
reply_status(const struct header *h, int32_t error)
{
	struct writer w = { 0 };

	w_header(&w, h->type, FLAG_REPLY, h->uuid, h->request);
	w_s32(&w, CC(',', 'e', 'r', 'r'), error);
	send_to_guest(&w);
}

/* ---- sessions */
enum { ITEM_FRAME, ITEM_FINISH };

struct item {
	struct item *next;
	int kind;
	int64_t frame;
	uint64_t request;       /* a synchronous frame's dfrm, or the dfin, answered from the worker */
	bool sync;
	uint8_t *data;
	uint32_t size;
};

#define PENDING_MAX 16

struct session {
	struct session *next;
	uint8_t uuid[16];
	uint32_t codec;
	pthread_mutex_t lock;
	pthread_cond_t wake, replied_cond;
	pthread_t worker;
	bool worker_made, stopping;
	struct item *head, *tail;
	/* FFmpeg */
	AVCodecContext *ctx;
	AVPacket *packet;
	AVFrame *picture;
	int width, height, depth;
	/* frames given to FFmpeg, not out yet */
	struct { int64_t frame; uint64_t request; bool sync; } pending[PENDING_MAX];
	int npending;
	/* the host's request awaiting the guest's reply */
	uint64_t next_request, awaited;
	bool replied;
	int32_t reply_error;
	bool reply_has_uuid;
	uint8_t reply_uuid[16];
	IOSurfaceRef reply_surface;
	uint64_t dbuf_pause_until;
	/* counts */
	uint64_t frames_in, frames_out, frames_dropped;
};

static pthread_mutex_t sessions_lock = PTHREAD_MUTEX_INITIALIZER;
static struct session *sessions;

static struct session *
find_session(const uint8_t uuid[16])
{
	for (struct session *s = sessions; s != NULL; s = s->next) {
		if (memcmp(s->uuid, uuid, 16) == 0) {
			return s;
		}
	}
	return NULL;
}

static uint64_t
now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}

/* a request of ours (Dbuf, Demt) and the guest's reply to it, two seconds at most; the session's lock is NOT held */
static bool
host_request(struct session *s, struct writer *w, uint64_t request)
{
	pthread_mutex_lock(&s->lock);
	s->awaited = request;
	s->replied = false;
	s->reply_has_uuid = false;
	if (s->reply_surface != NULL) {
		CFRelease(s->reply_surface);
		s->reply_surface = NULL;
	}
	pthread_mutex_unlock(&s->lock);
	send_to_guest(w);
	pthread_mutex_lock(&s->lock);
	struct timespec deadline;
	clock_gettime(CLOCK_REALTIME, &deadline);
	deadline.tv_sec += 2;
	while (!s->replied && !s->stopping) {
		if (pthread_cond_timedwait(&s->replied_cond, &s->lock, &deadline) != 0) {
			break;
		}
	}
	bool replied = s->replied;
	s->awaited = 0;
	pthread_mutex_unlock(&s->lock);
	return replied;
}

static void
answer_frame(struct session *s, uint64_t request, int64_t frame, int32_t error, bool sync)
{
	struct writer w = { 0 };

	(void)frame;
	w_header(&w, CC('d', 'f', 'r', 'm'), FLAG_REPLY, s->uuid, request);
	w_s32(&w, CC(',', 'e', 'r', 'r'), error);
	w_u32(&w, CC(',', 'i', 'n', 'f'), sync ? 0 : 1);
	send_to_guest(&w);
}

/* a frame handed over with no picture (dropped); a synchronous one's dfrm answered after it */
static void
hand_over_dropped(struct session *s, int64_t frame, uint64_t request, bool sync)
{
	struct writer w = { 0 };
	uint64_t id = ++s->next_request;

	w_header(&w, CC('D', 'e', 'm', 't'), FLAG_HOST_REQUEST, s->uuid, id);
	w_s64(&w, CC(',', 'f', 'r', 'm'), frame);
	w_s32(&w, CC(',', 'e', 'r', 'r'), 0);
	w_u32(&w, CC(',', 'i', 'n', 'f'), (sync ? 0 : 1) | 2);
	s->frames_dropped++;
	if (sync) {
		host_request(s, &w, id);
		answer_frame(s, request, frame, 0, true);
	} else {
		send_to_guest(&w);
	}
}

/* FFmpeg's planar picture into the guest's bi-planar surface (420v, or x420 for 10 bits) */
static bool
copy_into(IOSurfaceRef surface, const AVFrame *p, int depth)
{
	if (IOSurfaceLock(surface, 0, NULL) != 0) {
		return false;
	}
	uint8_t *y = IOSurfaceGetBaseAddressOfPlane(surface, 0), *uv = IOSurfaceGetBaseAddressOfPlane(surface, 1);
	size_t ys = IOSurfaceGetBytesPerRowOfPlane(surface, 0), uvs = IOSurfaceGetBytesPerRowOfPlane(surface, 1);
	int pw = (int)IOSurfaceGetWidthOfPlane(surface, 0), ph = (int)IOSurfaceGetHeightOfPlane(surface, 0);
	int w = p->width < pw ? p->width : pw, h = p->height < ph ? p->height : ph, cw = (w + 1) / 2, ch = (h + 1) / 2;

	if (y == NULL || uv == NULL || IOSurfaceGetPlaneCount(surface) < 2) {
		IOSurfaceUnlock(surface, 0, NULL);
		return false;
	}
	if (depth == 8) {
		for (int r = 0; r < h; r++) {
			memcpy(y + ys * (size_t)r, p->data[0] + p->linesize[0] * (ptrdiff_t)r, (size_t)w);
		}
		for (int r = 0; r < ch; r++) {
			const uint8_t *u = p->data[1] + p->linesize[1] * (ptrdiff_t)r, *v = p->data[2] + p->linesize[2] * (ptrdiff_t)r;
			uint8_t *o = uv + uvs * (size_t)r;

			for (int x = 0; x < cw; x++) {
				o[2 * x] = u[x];
				o[2 * x + 1] = v[x];
			}
		}
	} else {
		int shift = 16 - depth;

		for (int r = 0; r < h; r++) {
			const uint16_t *src = (const uint16_t *)(p->data[0] + p->linesize[0] * (ptrdiff_t)r);
			uint16_t *o = (uint16_t *)(y + ys * (size_t)r);

			for (int x = 0; x < w; x++) {
				o[x] = (uint16_t)(src[x] << shift);
			}
		}
		for (int r = 0; r < ch; r++) {
			const uint16_t *u = (const uint16_t *)(p->data[1] + p->linesize[1] * (ptrdiff_t)r);
			const uint16_t *v = (const uint16_t *)(p->data[2] + p->linesize[2] * (ptrdiff_t)r);
			uint16_t *o = (uint16_t *)(uv + uvs * (size_t)r);

			for (int x = 0; x < cw; x++) {
				o[2 * x] = (uint16_t)(u[x] << shift);
				o[2 * x + 1] = (uint16_t)(v[x] << shift);
			}
		}
	}
	IOSurfaceUnlock(surface, 0, NULL);
	return true;
}

/* Dbuf for a decoded picture, the copy, then Demt */
static void
emit_picture(struct session *s, int64_t frame, uint64_t request, bool sync, const AVFrame *picture)
{
	/* only 4:2:0 planar pictures of the depth the session's surfaces were asked for (Dpba) */
	const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(picture->format);
	int depth = desc != NULL ? desc->comp[0].depth : 0;
	bool fits = desc != NULL && desc->log2_chroma_w == 1 && desc->log2_chroma_h == 1 && desc->nb_components == 3 &&
	    (desc->flags & AV_PIX_FMT_FLAG_PLANAR) && (depth > 8) == (s->depth > 8) && depth <= 10;
	if (!fits || now_ms() < s->dbuf_pause_until) {
		if (!fits && s->frames_dropped < 3) {
			vtpv_say("paravirtual: picture format %s not for this session: dropped", desc != NULL ? desc->name : "?");
		}
		hand_over_dropped(s, frame, request, sync);
		return;
	}
	struct writer w = { 0 };
	uint64_t id = ++s->next_request;

	w_header(&w, CC('D', 'b', 'u', 'f'), FLAG_HOST_REQUEST, s->uuid, id);
	w_s64(&w, CC(',', 'f', 'r', 'm'), frame);
	bool replied = host_request(s, &w, id);

	pthread_mutex_lock(&s->lock);
	IOSurfaceRef surface = s->reply_surface;
	s->reply_surface = NULL;
	bool good = replied && s->reply_error == 0 && s->reply_has_uuid && surface != NULL;
	uint8_t pixel_buffer[16];
	memcpy(pixel_buffer, s->reply_uuid, 16);
	int32_t error = s->reply_error;
	pthread_mutex_unlock(&s->lock);
	if (!good) {
		if (!replied) {
			s->dbuf_pause_until = now_ms() + 500;   /* each more would wait its two seconds behind it */
		}
		if (s->frames_dropped < 3) {
			vtpv_say("paravirtual: no pixel buffer for frame %lld (%s, error %d)", (long long)frame,
			    replied ? "answered" : "no answer", (int)error);
		}
		if (surface != NULL) {
			CFRelease(surface);
		}
		hand_over_dropped(s, frame, request, sync);
		return;
	}
	bool copied = copy_into(surface, picture, depth);
	CFRelease(surface);

	struct writer e = { 0 };
	uint64_t emit = ++s->next_request;

	w_header(&e, CC('D', 'e', 'm', 't'), FLAG_HOST_REQUEST, s->uuid, emit);
	w_s64(&e, CC(',', 'f', 'r', 'm'), frame);
	w_s32(&e, CC(',', 'e', 'r', 'r'), copied ? 0 : -12911);
	w_u32(&e, CC(',', 'i', 'n', 'f'), sync ? 0 : 1);
	w_uuid(&e, CC(',', 'u', 'u', 'i'), pixel_buffer);
	if (s->frames_out++ == 0) {
		vtpv_say("paravirtual: first picture %dx%d (%d bits)", picture->width, picture->height, s->depth);
	}
	if (sync) {
		host_request(s, &e, emit);
		answer_frame(s, request, frame, 0, true);
	} else {
		send_to_guest(&e);
	}
}

static bool
take_pending(struct session *s, int64_t frame, uint64_t *request, bool *sync)
{
	for (int i = 0; i < s->npending; i++) {
		if (s->pending[i].frame == frame) {
			*request = s->pending[i].request;
			*sync = s->pending[i].sync;
			memmove(&s->pending[i], &s->pending[i + 1], (size_t)(s->npending - i - 1) * sizeof(s->pending[0]));
			s->npending--;
			return true;
		}
	}
	return false;
}

static void
receive_pictures(struct session *s)
{
	for (;;) {
		int r = avcodec_receive_frame(s->ctx, s->picture);

		if (r < 0) {
			return;
		}
		int64_t frame = (int64_t)(intptr_t)s->picture->opaque;
		uint64_t request = 0;
		bool sync = false;

		if (take_pending(s, frame, &request, &sync)) {
			emit_picture(s, frame, request, sync, s->picture);
		}
		av_frame_unref(s->picture);
	}
}

/* the oldest frames FFmpeg never gave out, given up (dropped) past `keep` */
static void
drop_pending(struct session *s, int keep)
{
	while (s->npending > keep) {
		int64_t frame = s->pending[0].frame;
		uint64_t request = s->pending[0].request;
		bool sync = s->pending[0].sync;

		memmove(&s->pending[0], &s->pending[1], (size_t)(s->npending - 1) * sizeof(s->pending[0]));
		s->npending--;
		hand_over_dropped(s, frame, request, sync);
	}
}

static void *
worker_main(void *argument)
{
	struct session *s = argument;

	pthread_setname_np("vtpv decoder");
	for (;;) {
		pthread_mutex_lock(&s->lock);
		while (s->head == NULL && !s->stopping) {
			pthread_cond_wait(&s->wake, &s->lock);
		}
		if (s->stopping) {
			pthread_mutex_unlock(&s->lock);
			break;
		}
		struct item *it = s->head;
		s->head = it->next;
		if (s->head == NULL) {
			s->tail = NULL;
		}
		pthread_mutex_unlock(&s->lock);

		if (it->kind == ITEM_FRAME) {
			if (s->npending == PENDING_MAX) {
				drop_pending(s, PENDING_MAX - 1);
			}
			s->pending[s->npending].frame = it->frame;
			s->pending[s->npending].request = it->request;
			s->pending[s->npending].sync = it->sync;
			s->npending++;
			s->packet->data = it->data;
			s->packet->size = (int)it->size;
			s->packet->opaque = (void *)(intptr_t)it->frame;
			int r = avcodec_send_packet(s->ctx, s->packet);
			s->packet->data = NULL;
			s->packet->size = 0;
			if (r < 0 && r != AVERROR(EAGAIN)) {
				uint64_t request = 0;
				bool sync = false;

				if (take_pending(s, it->frame, &request, &sync)) {
					hand_over_dropped(s, it->frame, request, sync);
				}
			}
			receive_pictures(s);
			/*
			 * Our FFmpeg gives each picture out in decode order, at once: a frame that gave none now (parameter sets
			 * only, an error) never will. A synchronous one is handed over dropped at once -- its sender waits for the
			 * answer before it sends the next -- and asynchronous ones left behind long are given up too.
			 */
			uint64_t request = 0;
			bool sync = false;
			if (it->sync && take_pending(s, it->frame, &request, &sync)) {
				hand_over_dropped(s, it->frame, request, sync);
			}
			drop_pending(s, 8);
		} else {
			/* dfin: every frame given so far out, the decoder ready for more, then the answer */
			avcodec_send_packet(s->ctx, NULL);
			receive_pictures(s);
			drop_pending(s, 0);
			avcodec_flush_buffers(s->ctx);
			struct header h = { .type = CC('d', 'f', 'i', 'n'), .request = it->request };
			memcpy(h.uuid, s->uuid, 16);
			reply_status(&h, 0);
		}
		free(it->data);
		free(it);
	}
	return NULL;
}

static void
enqueue(struct session *s, struct item *it)
{
	pthread_mutex_lock(&s->lock);
	if (s->tail != NULL) {
		s->tail->next = it;
	} else {
		s->head = it;
	}
	s->tail = it;
	pthread_cond_signal(&s->wake);
	pthread_mutex_unlock(&s->lock);
}

/* the session's decoder and worker gone (frames still queued: answered as an ended session's) */
static void
teardown(struct session *s)
{
	if (s->worker_made) {
		pthread_mutex_lock(&s->lock);
		s->stopping = true;
		pthread_cond_broadcast(&s->wake);
		pthread_cond_broadcast(&s->replied_cond);
		pthread_mutex_unlock(&s->lock);
		pthread_join(s->worker, NULL);
		s->worker_made = false;
	}
	for (struct item *it = s->head, *next; it != NULL; it = next) {
		next = it->next;
		if (it->kind == ITEM_FRAME && it->sync) {
			answer_frame(s, it->request, it->frame, -12903, true);
		}
		free(it->data);
		free(it);
	}
	s->head = s->tail = NULL;
	for (int i = 0; i < s->npending; i++) {
		if (s->pending[i].sync) {
			answer_frame(s, s->pending[i].request, s->pending[i].frame, -12903, true);
		}
	}
	s->npending = 0;
	if (s->ctx != NULL) {
		avcodec_free_context(&s->ctx);
	}
	if (s->packet != NULL) {
		av_packet_free(&s->packet);
	}
	if (s->picture != NULL) {
		av_frame_free(&s->picture);
	}
	if (s->reply_surface != NULL) {
		CFRelease(s->reply_surface);
		s->reply_surface = NULL;
	}
	s->stopping = false;
	if (s->frames_in) {
		vtpv_say("paravirtual: session ended: %llu frames in, %llu out, %llu dropped", (unsigned long long)s->frames_in,
		    (unsigned long long)s->frames_out, (unsigned long long)s->frames_dropped);
	}
}

/* ---- the guest's requests */
static void
decoder_list(const struct header *h)
{
	static const char *const codecs[][3] = {
		{ "avc1", "com.ioshyper.videodecoder.ffmpeg.avc", "ios-hyper Video Decoder - AVC (FFmpeg)" },
		{ "hvc1", "com.ioshyper.videodecoder.ffmpeg.hevc", "ios-hyper Video Decoder - HEVC (FFmpeg)" },
	};
	CFMutableArrayRef list = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
	int rating = 400;
	CFNumberRef rating_number = CFNumberCreate(NULL, kCFNumberIntType, &rating);

	for (size_t i = 0; i < sizeof(codecs) / sizeof(codecs[0]); i++) {
		CFStringRef type = CFStringCreateWithCString(NULL, codecs[i][0], kCFStringEncodingUTF8);
		CFArrayRef types = CFArrayCreate(NULL, (const void **)&type, 1, &kCFTypeArrayCallBacks);
		CFStringRef id = CFStringCreateWithCString(NULL, codecs[i][1], kCFStringEncodingUTF8);
		CFStringRef name = CFStringCreateWithCString(NULL, codecs[i][2], kCFStringEncodingUTF8);
		const void *keys[] = { CFSTR("VTCodecType"), CFSTR("CMClassImplementationName"), CFSTR("IsPreferredInternalPlugin"),
		    CFSTR("VTRating"), CFSTR("CMClassImplementationID") };
		const void *values[] = { types, name, kCFBooleanFalse, rating_number, id };
		CFDictionaryRef entry = CFDictionaryCreate(NULL, keys, values, 5, &kCFTypeDictionaryKeyCallBacks,
		    &kCFTypeDictionaryValueCallBacks);

		CFArrayAppendValue(list, entry);
		CFRelease(entry); CFRelease(name); CFRelease(id); CFRelease(types); CFRelease(type);
	}
	struct writer w = { 0 };

	w_header(&w, h->type, FLAG_REPLY, h->uuid, h->request);
	w_plist(&w, CC(',', 'd', 'e', 'c'), list);
	w_u32(&w, CC(',', 'v', 'e', 'r'), 6);
	send_to_guest(&w);
	CFRelease(rating_number);
	CFRelease(list);
}

/* no encoders: VideoToolbox keeps its own (there are none on this phone either way) */
static void
encoder_list(const struct header *h)
{
	CFArrayRef none = CFArrayCreate(NULL, NULL, 0, &kCFTypeArrayCallBacks);
	struct writer w = { 0 };

	w_header(&w, h->type, FLAG_REPLY, h->uuid, h->request);
	w_plist(&w, CC(',', 'e', 'n', 'c'), none);
	w_u32(&w, CC(',', 'v', 'e', 'r'), 6);
	send_to_guest(&w);
	CFRelease(none);
}

static void
create_decoder(const struct header *h, const uint8_t *m, uint32_t n)
{
	int32_t codec = 0;
	struct session *s = find_session(h->uuid);

	param_s32(m, n, CC(',', 'c', 'o', 'd'), &codec);
	if (s == NULL) {
		s = calloc(1, sizeof(*s));
		if (s == NULL) {
			reply_status(h, -12904);
			return;
		}
		memcpy(s->uuid, h->uuid, 16);
		pthread_mutex_init(&s->lock, NULL);
		pthread_cond_init(&s->wake, NULL);
		pthread_cond_init(&s->replied_cond, NULL);
		s->next = sessions;
		sessions = s;
	}
	s->codec = (uint32_t)codec;
	const void *keys[] = { CFSTR("VTHostBuildVersion") };
	const void *values[] = { CFSTR("ios-hyper FFmpeg") };
	CFDictionaryRef info = CFDictionaryCreate(NULL, keys, values, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	struct writer w = { 0 };

	w_header(&w, h->type, FLAG_REPLY, h->uuid, h->request);
	w_s32(&w, CC(',', 'e', 'r', 'r'), 0);
	w_u32(&w, CC(',', 'v', 'e', 'r'), 6);
	w_plist(&w, CC(',', 'h', 'i', 'n'), info);
	send_to_guest(&w);
	CFRelease(info);
}

static CFNumberRef
number(int64_t v)
{
	return CFNumberCreate(NULL, kCFNumberSInt64Type, &v);
}

/* Dpba: the pixel buffers the guest should make for the session's pictures */
static void
pixel_buffer_attributes(struct session *s)
{
	int64_t format = s->depth > 8 ? CC('x', '4', '2', '0') : CC('4', '2', '0', 'v');
	CFNumberRef f = number(format);
	CFArrayRef formats = CFArrayCreate(NULL, (const void **)&f, 1, &kCFTypeArrayCallBacks);
	CFDictionaryRef surface = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFNumberRef width = number(s->width), height = number(s->height), row = number(s->depth > 8 ? 64 : 128), plane = number(256);
	const void *keys[] = { CFSTR("Width"), CFSTR("Height"), CFSTR("PixelFormatType"), CFSTR("BytesPerRowAlignment"),
	    CFSTR("PlaneAlignment"), CFSTR("IOSurfaceProperties") };
	const void *values[] = { width, height, formats, row, plane, surface };
	CFDictionaryRef attributes = CFDictionaryCreate(NULL, keys, values, 6, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	struct writer w = { 0 };

	w_header(&w, CC('D', 'p', 'b', 'a'), 0, s->uuid, 0);
	w_plist(&w, CC(',', 'p', 'b', 'a'), attributes);
	send_to_guest(&w);
	CFRelease(attributes); CFRelease(width); CFRelease(height); CFRelease(row); CFRelease(plane);
	CFRelease(surface); CFRelease(formats); CFRelease(f);
}

/* dsta: the format; FFmpeg opened with the configuration record as its extradata (the samples stay length-prefixed) */
static int32_t
start_session(struct session *s, const uint8_t *m, uint32_t n)
{
	uint32_t type, size;
	const uint8_t *fds;

	if (!param(m, n, CC(',', 'f', 'd', 's'), &type, &fds, &size) || size < 86 || be32(fds) < 86 || be32(fds) > size) {
		return -12902;
	}
	uint32_t codec = be32(fds + 4), width = (uint32_t)fds[32] << 8 | fds[33], height = (uint32_t)fds[34] << 8 | fds[35];
	const uint8_t *extensions = fds + 86;
	uint32_t extensions_size = be32(fds) - 86;
	struct atom record;
	int depth = 8;
	enum AVCodecID id;

	if (codec == CC('a', 'v', 'c', '1')) {
		if (!find_atom(extensions, extensions_size, CC('a', 'v', 'c', 'C'), &record) || record.size < 4) {
			return -12910;
		}
		uint8_t profile = record.body[1];
		if (profile != 66 && profile != 77 && profile != 100) {
			return -12910;   /* not 8-bit 4:2:0 (High 10, 4:2:2, 4:4:4): VideoToolbox decodes it another way */
		}
		id = AV_CODEC_ID_H264;
	} else if (codec == CC('h', 'v', 'c', '1') || codec == CC('h', 'e', 'v', '1')) {
		if (!find_atom(extensions, extensions_size, CC('h', 'v', 'c', 'C'), &record) || record.size < 23) {
			return -12910;
		}
		int chroma = record.body[16] & 3, luma_depth = (record.body[17] & 7) + 8, chroma_depth = (record.body[18] & 7) + 8;
		if (chroma != 1 || luma_depth > 10 || chroma_depth > 10) {
			return -12910;
		}
		depth = luma_depth > 8 ? 10 : 8;
		id = AV_CODEC_ID_HEVC;
	} else {
		return -12906;
	}
	teardown(s);
	const AVCodec *decoder = avcodec_find_decoder(id);
	s->ctx = decoder != NULL ? avcodec_alloc_context3(decoder) : NULL;
	s->packet = av_packet_alloc();
	s->picture = av_frame_alloc();
	if (s->ctx == NULL || s->packet == NULL || s->picture == NULL) {
		teardown(s);
		return -12911;
	}
	s->ctx->extradata = av_mallocz(record.size + AV_INPUT_BUFFER_PADDING_SIZE);
	if (s->ctx->extradata != NULL) {
		memcpy(s->ctx->extradata, record.body, record.size);
		s->ctx->extradata_size = (int)record.size;
	}
	s->ctx->width = (int)width;
	s->ctx->height = (int)height;
	s->ctx->flags |= AV_CODEC_FLAG_COPY_OPAQUE | AV_CODEC_FLAG_LOW_DELAY;   /* (our FFmpeg's decode order: videodec.c) */
	s->ctx->thread_count = 4;
	s->ctx->thread_type = FF_THREAD_SLICE;
	int r = avcodec_open2(s->ctx, decoder, NULL);
	if (r < 0) {
		vtpv_say("paravirtual: %ux%u: FFmpeg would not open (%d)", width, height, r);
		teardown(s);
		return -12911;
	}
	s->width = (int)width;
	s->height = (int)height;
	s->depth = depth;
	s->dbuf_pause_until = 0;
	if (pthread_create(&s->worker, NULL, worker_main, s) != 0) {
		teardown(s);
		return -12904;
	}
	s->worker_made = true;
	vtpv_say("paravirtual: session %s %ux%u, %d bits", id == AV_CODEC_ID_H264 ? "H.264" : "HEVC", width, height, depth);
	pixel_buffer_attributes(s);
	return 0;
}

/* dfrm: the sample (the sdat atom of the sample buffer), for the worker */
static int32_t
queue_frame(struct session *s, const uint8_t *m, uint32_t n, uint64_t request, bool sync)
{
	int64_t frame = 0;
	uint32_t type, size;
	const uint8_t *sbf;
	struct atom sbuf, sdat;

	param_s64(m, n, CC(',', 'f', 'r', 'm'), &frame);
	if (!s->worker_made || !param(m, n, CC(',', 's', 'b', 'f'), &type, &sbf, &size) ||
	    !find_atom(sbf, size, CC('s', 'b', 'u', 'f'), &sbuf) || !find_atom(sbuf.body, sbuf.size, CC('s', 'd', 'a', 't'), &sdat)) {
		return -12902;
	}
	struct item *it = calloc(1, sizeof(*it));
	uint8_t *data = malloc(sdat.size + AV_INPUT_BUFFER_PADDING_SIZE);
	if (it == NULL || data == NULL) {
		free(it);
		free(data);
		return -12904;
	}
	memcpy(data, sdat.body, sdat.size);
	memset(data + sdat.size, 0, AV_INPUT_BUFFER_PADDING_SIZE);
	it->kind = ITEM_FRAME;
	it->frame = frame;
	it->request = request;
	it->sync = sync;
	it->data = data;
	it->size = sdat.size;
	s->frames_in++;
	enqueue(s, it);
	return 0;
}

/* a reply of the guest's to a request of ours */
static void
guest_reply(const struct header *h, const uint8_t *m, uint32_t n, IOSurfaceRef surface)
{
	pthread_mutex_lock(&sessions_lock);
	struct session *s = find_session(h->uuid);
	if (s == NULL) {
		pthread_mutex_unlock(&sessions_lock);
		return;
	}
	int32_t error = 0;
	uint32_t type, size;
	const uint8_t *uuid;

	param_s32(m, n, CC(',', 'e', 'r', 'r'), &error);
	bool has_uuid = h->type == CC('D', 'b', 'u', 'f') && error == 0 && param(m, n, CC(',', 'u', 'u', 'i'), &type, &uuid, &size) &&
	    size >= 16;
	pthread_mutex_lock(&s->lock);
	if (s->awaited == h->request) {
		s->reply_error = error;
		s->reply_has_uuid = has_uuid;
		if (has_uuid) {
			memcpy(s->reply_uuid, uuid, 16);
		}
		if (s->reply_surface != NULL) {
			CFRelease(s->reply_surface);
		}
		s->reply_surface = has_uuid && surface != NULL ? (IOSurfaceRef)CFRetain(surface) : NULL;
		s->replied = true;
		pthread_cond_broadcast(&s->replied_cond);
	}
	pthread_mutex_unlock(&s->lock);
	pthread_mutex_unlock(&sessions_lock);
}

/* one message from the guest, on the guest's thread */
static void
host_message(const uint8_t *m, uint32_t n, IOSurfaceRef surface)
{
	struct header h;

	if (!read_header(m, n, &h)) {
		return;
	}
	if (h.flags & FLAG_GUEST_REPLY) {
		guest_reply(&h, m, n, surface);
		return;
	}
	pthread_mutex_lock(&sessions_lock);
	struct session *s = find_session(h.uuid);
	switch (h.type) {
	case CC('d', 'e', 'c', 's'):
		decoder_list(&h);
		break;
	case CC('e', 'n', 'c', 's'):
		encoder_list(&h);
		break;
	case CC('+', 'd', 'e', 'c'):
		create_decoder(&h, m, n);
		break;
	case CC('d', 's', 'e', 't'):
	case CC('d', 'm', 'u', 'l'):
		reply_status(&h, 0);
		break;
	case CC('d', 's', 't', 'a'): {
		int32_t error = s != NULL ? start_session(s, m, n) : -12903;
		reply_status(&h, error);
		break;
	}
	case CC('d', 's', 'u', 'p'): {
		const void *tk[] = { CFSTR("PropertyType"), CFSTR("ReadWriteStatus") };
		const void *tv[] = { CFSTR("Boolean"), CFSTR("ReadOnly") };
		CFDictionaryRef kind = CFDictionaryCreate(NULL, tk, tv, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		const void *nk[] = { CFSTR("UsingHardwareAcceleratedVideoDecoder") };
		const void *nv[] = { kind };
		CFDictionaryRef supported = CFDictionaryCreate(NULL, nk, nv, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		struct writer w = { 0 };

		w_header(&w, h.type, FLAG_REPLY, h.uuid, h.request);
		w_s32(&w, CC(',', 'e', 'r', 'r'), 0);
		w_plist(&w, CC(',', 's', 'u', 'p'), supported);
		send_to_guest(&w);
		CFRelease(supported);
		CFRelease(kind);
		break;
	}
	case CC('d', 'c', 'o', 'p'): {
		uint32_t type, size;
		const uint8_t *key;
		bool known = false;

		if (param(m, n, CC(',', 'k', 'e', 'y'), &type, &key, &size)) {
			CFDataRef data = CFDataCreateWithBytesNoCopy(NULL, key, size, kCFAllocatorNull);
			CFPropertyListRef name = data != NULL ? CFPropertyListCreateWithData(NULL, data, 0, NULL, NULL) : NULL;

			known = name != NULL && CFGetTypeID(name) == CFStringGetTypeID() &&
			    CFEqual(name, CFSTR("UsingHardwareAcceleratedVideoDecoder"));
			if (name != NULL) {
				CFRelease(name);
			}
			if (data != NULL) {
				CFRelease(data);
			}
		}
		if (known) {
			struct writer w = { 0 };

			w_header(&w, h.type, FLAG_REPLY, h.uuid, h.request);
			w_s32(&w, CC(',', 'e', 'r', 'r'), 0);
			w_plist(&w, CC(',', 'v', 'a', 'l'), kCFBooleanTrue);
			send_to_guest(&w);
		} else {
			reply_status(&h, -12900);   /* kVTPropertyNotSupportedErr */
		}
		break;
	}
	case CC('d', 'f', 'r', 'm'): {
		int32_t flags = 0;

		param_s32(m, n, CC(',', 'd', 'f', 'l'), &flags);
		bool sync = !(flags & 1);   /* kVTDecodeFrame_EnableAsynchronousDecompression */
		int32_t error = s != NULL ? queue_frame(s, m, n, h.request, sync) : -12903;
		if (error != 0 || !sync) {
			/* an asynchronous frame answered at once; a synchronous one after its picture (the worker) */
			struct writer w = { 0 };

			w_header(&w, h.type, FLAG_REPLY, h.uuid, h.request);
			w_s32(&w, CC(',', 'e', 'r', 'r'), error);
			w_u32(&w, CC(',', 'i', 'n', 'f'), sync ? 0 : 1);
			send_to_guest(&w);
		}
		break;
	}
	case CC('d', 'f', 'i', 'n'):
		if (s != NULL && s->worker_made) {
			struct item *it = calloc(1, sizeof(*it));

			if (it != NULL) {
				it->kind = ITEM_FINISH;
				it->request = h.request;
				enqueue(s, it);
				break;
			}
		}
		reply_status(&h, 0);
		break;
	case CC('d', 'i', 'n', 'v'):
		if (s != NULL) {
			teardown(s);
		}
		reply_status(&h, 0);
		break;
	case CC('-', 'd', 'e', 'c'):
		if (s != NULL) {
			teardown(s);
			for (struct session **at = &sessions; *at != NULL; at = &(*at)->next) {
				if (*at == s) {
					*at = s->next;
					break;
				}
			}
			pthread_mutex_destroy(&s->lock);
			pthread_cond_destroy(&s->wake);
			pthread_cond_destroy(&s->replied_cond);
			free(s);
		}
		break;
	default:
		if (h.flags & FLAG_REQUEST) {
			reply_status(&h, -12900);
		}
		break;
	}
	pthread_mutex_unlock(&sessions_lock);
}

/* ---- the four functions of VideoToolboxParavirtualizationSupport, taken over */
struct segment { const void *bytes; size_t length; };

static bool vtpv_on, vtpv_asked;

static int
my_setup(alloc_block alloc, deliver_block deliver, release_block release)
{
	static dispatch_once_t once;
	static int status = -19090;   /* kVTCouldNotFindVideoDecoderErr-like "no host": VideoToolbox keeps its own */

	dispatch_once(&once, ^{
		/*
		 * (asked here, not from the constructor: VideoToolbox asks this the first time it lists its decoders, which our own
		 * VTRegisterVideoDecoder calls in videodec.c's constructor can be -- menu98 12-18: answered "no host" before
		 * vtpv_start ran, for good)
		 */
		vtpv_on = access("/private/var/tmp/vtpv-off", F_OK) != 0;
		vtpv_asked = true;
		if (!vtpv_on || alloc == NULL || deliver == NULL || release == NULL) {
			vtpv_say("paravirtual decoders: asked, %s", vtpv_on ? "no handlers" : "off (/private/var/tmp/vtpv-off)");
			return;
		}
		guest_alloc = Block_copy(alloc);
		guest_deliver = Block_copy(deliver);
		guest_release = Block_copy(release);
		to_guest_queue = dispatch_queue_create("com.ioshyper.vtpv.host-to-guest", DISPATCH_QUEUE_SERIAL);
		status = 0;
		vtpv_say("paravirtual decoders: the host is here (H.264, HEVC by FFmpeg)");
	});
	return status;
}

static int
my_register(const uint8_t *uuid)
{
	(void)uuid;
	return guest_alloc != NULL ? 0 : -19090;
}

static int
my_deregister(const uint8_t *uuid)
{
	(void)uuid;
	return guest_alloc != NULL ? 0 : -19090;
}

static int
my_send(const struct segment *segments, size_t count, IOSurfaceRef *surfaces, size_t surface_count)
{
	if (guest_alloc == NULL) {
		return -19090;
	}
	if (segments == NULL || count == 0 || surface_count > 5) {
		return -12902;
	}
	size_t total = 0;
	for (size_t i = 0; i < count; i++) {
		if (segments[i].bytes == NULL) {
			return -12902;
		}
		total += segments[i].length;
	}
	if (total < HEADER_BYTES || total > (64u << 20)) {
		return -12902;
	}
	uint8_t stack[4096];
	uint8_t *message = total <= sizeof(stack) ? stack : malloc(total);
	if (message == NULL) {
		return -12904;
	}
	size_t at = 0;
	for (size_t i = 0; i < count; i++) {
		memcpy(message + at, segments[i].bytes, segments[i].length);
		at += segments[i].length;
	}
	host_message(message, (uint32_t)total, surfaces != NULL && surface_count > 0 ? surfaces[0] : NULL);
	if (message != stack) {
		free(message);
	}
	return 0;
}

/*
 * The four functions taken over where they are: each one's first 16 bytes become "ldr x16, 8; br x16; .quad ours".
 * (menu99 12-18: __DATA,__interpose did not reach VideoToolbox's calls, which go from the shared cache to the shared cache:
 * "asked never".) As audio_plugin.c patches CoreAudio. VideoToolbox's call (braa through its GOT) lands at the function's
 * start, the branch keeps its return address: ours returns to VideoToolbox.
 */
static bool
patch_jump(void *target, const void *to)
{
	uintptr_t address = (uintptr_t)target, page = address & ~(uintptr_t)(vm_page_size - 1);
	uint32_t code[4] = { 0x58000050, 0xd61f0200, (uint32_t)(uintptr_t)to, (uint32_t)((uintptr_t)to >> 32) };

	if (((address + sizeof(code) - 1) & ~(uintptr_t)(vm_page_size - 1)) != page) {
		return false;   /* (would cross a page: not here, the four start inside theirs) */
	}
	kern_return_t kr = vm_protect(mach_task_self(), page, vm_page_size, false,
	    VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXECUTE | VM_PROT_COPY);
	bool both = kr == KERN_SUCCESS;
	if (!both) {
		kr = vm_protect(mach_task_self(), page, vm_page_size, false, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	}
	if (kr != KERN_SUCCESS) {
		return false;
	}
	volatile uint32_t *p = (volatile uint32_t *)address;
	/* the address words first, the branch last: a thread running in meanwhile sees the old code or the whole jump */
	p[2] = code[2];
	p[3] = code[3];
	p[1] = code[1];
	p[0] = code[0];
	vm_protect(mach_task_self(), page, vm_page_size, false, VM_PROT_READ | VM_PROT_EXECUTE);
	sys_icache_invalidate((void *)address, sizeof(code));
	return true;
}

static int
take_over(void)
{
	static const char path[] =
	    "/System/Library/PrivateFrameworks/VideoToolboxParavirtualizationSupport.framework/VideoToolboxParavirtualizationSupport";
	static const struct { const char *name; const void *ours; } four[] = {
		{ "VTParavirtualizationGuestSupportSetUpWithHandlers", (const void *)my_setup },
		{ "VTParavirtualizationGuestSupportRegisterGuestUUID", (const void *)my_register },
		{ "VTParavirtualizationGuestSupportDeregisterGuestUUID", (const void *)my_deregister },
		{ "VTParavirtualizationGuestSupportSendRawMessageToHost", (const void *)my_send },
	};
	void *framework = dlopen(path, RTLD_LAZY | RTLD_NOLOAD);
	int done = 0;

	if (framework == NULL) {
		framework = dlopen(path, RTLD_LAZY);
	}
	if (framework == NULL) {
		vtpv_say("paravirtual decoders: no bridge framework");
		return 0;
	}
	for (size_t i = 0; i < 4; i++) {
		void *target = dlsym(framework, four[i].name);
		const void *ours = ptrauth_strip(four[i].ours, ptrauth_key_function_pointer);

		if (target == NULL) {
			vtpv_say("paravirtual decoders: no %s", four[i].name);
			continue;
		}
		target = ptrauth_strip(target, ptrauth_key_function_pointer);
		if (patch_jump(target, ours)) {
			done++;
		} else {
			vtpv_say("paravirtual decoders: %s not patched", four[i].name);
		}
	}
	return done;
}
/*
 * VideoToolbox asks the bridge once per process (VTParavirtualizationIsRunningInGuest: dispatch_once, the answer kept). If
 * it asked before the four were taken over, its "no" stands: then its once-flag is cleared and it asks again -- only where
 * its code is the 24A437 code read for this (adrp/ldr of the flag, cmn #1, b.ne, adrp/ldr of the answer, cmp, cset), the
 * flag's and the answer's addresses decoded from those instructions.
 */
static const uint32_t guest_check_code[8] = {
	0xb02c0788, 0xf943d108, 0xb100051f, 0x540000c1, 0xb02c0788, 0xb9477508, 0x7100011f, 0x1a9f17e0,
};

static uintptr_t
adrp_page(uintptr_t pc, uint32_t w)
{
	int64_t imm = (int64_t)((((w >> 5) & 0x7ffff) << 2) | ((w >> 29) & 3));

	if (imm & (1 << 20)) {
		imm -= 1 << 21;
	}
	return (pc & ~(uintptr_t)0xfff) + (uintptr_t)(imm << 12);
}

static bool
clear_guest_check(const void *function)
{
	const uint32_t *code = function;

	if (memcmp(code, guest_check_code, sizeof(guest_check_code)) != 0) {
		vtpv_say("paravirtual decoders: VideoToolbox's guest check is not the code expected: left alone");
		return false;
	}
	uintptr_t pc = (uintptr_t)code;
	volatile long *once = (volatile long *)(adrp_page(pc, code[0]) + ((code[1] >> 10) & 0xfff) * 8);
	volatile int32_t *answer = (volatile int32_t *)(adrp_page(pc + 16, code[4]) + ((code[5] >> 10) & 0xfff) * 4);

	if (*once != -1) {
		return false;   /* never asked: nothing to clear */
	}
	vtpv_say("paravirtual decoders: VideoToolbox had asked already (answer %d): asking again", (int)*answer);
	*once = 0;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	return true;
}

/* called from videodec.c's constructor, before its decoders are registered */
void
vtpv_start(void)
{
	bool asked = vtpv_asked;
	int patched = asked ? 0 : take_over();
	void *check = dlsym(RTLD_DEFAULT, "VTParavirtualizationIsRunningInGuest");
	bool (*in_guest)(void) = (bool (*)(void))check;
	int yes = in_guest != NULL ? in_guest() : -1;
	bool again = false;

	if (yes == 0 && !vtpv_asked && patched == 4 && access("/private/var/tmp/vtpv-off", F_OK) != 0 &&
	    clear_guest_check(ptrauth_strip(check, ptrauth_key_function_pointer))) {
		again = true;
		yes = in_guest();
	}
	vtpv_say("paravirtual decoders: %d of 4 patched; VideoToolbox in guest %d (asked %s%s)", patched, yes,
	    asked ? "before" : vtpv_asked ? "now" : "never", again ? ", second time" : "");
}