/*
 * frpc=1 (popsicle): FastRPC to the audio DSP's sensors protection domain, and the file service its sensor hub needs.
 *
 * Why (2026-12-02): the hub (Qualcomm SEE, QMI service 400, board/ssc_sm8850.h) runs, but lists no physical sensor:
 * every chip driver is built into the DSP's firmware, and their configuration -- json.lst and the JSONs it names, and the
 * registry it parses them into -- the hub reads, and writes, through files of the applications processor. On Android
 * /vendor/bin/sscrpcd ("sscrpcd sensorspd adsp") is that file service: it attaches to the sensors PD over FastRPC, makes
 * itself the PD's listener and answers its apps_std calls (fopen, fread, opendir, stat ...). This file does the same in
 * the kernel, from a pack of HyperOS's files baked into the small image (/hakios/share/sensors.pack, work/sensors/
 * mkpack.py), and keeps what the hub writes (the registry, rewritten every boot) in memory: nothing is written to storage.
 *
 * Included by sm8850_dsp.c (its GLINK channel "fastrpcglink-apps-dsp", its SMMU helpers). The protocol, from Qualcomm's
 * dsp-kernel adsprpc.c and Linux's drivers/misc/fastrpc.c (both GPL-2.0, read for the wire format; nothing copied), and
 * hexagonrpcd / ios-redfin's fastrpcd (GPL-3.0, read for the interface definitions):
 *
 *   a call: 40 bytes on the channel { u32 pid, tid; u64 ctx; u32 handle, sc; u64 addr, size }. ctx = our number << 8 |
 *     the PD (2: sensors); pid 0 for the attach, our client id after; sc = method << 24 | in buffers << 16 | out << 8.
 *     addr/size: one buffer the DSP reads: per argument {u64 pv, len}, then {u32 num, pgidx}, then {u64 addr, size} of
 *     its pages, then 16 u64 fds + 64 u32 crcs (zero), then the arguments' bytes, each at 128-byte alignment.
 *     Every address the DSP is given is IOVA | 5 << 56: context bank 5 = compute-cb@3 (pd-type 3, sensors static PD),
 *     streams 0x1005 (mask 0x80) and 0x1045 (mask 0x20) of the apps SMMU (the tree's lpass qcom,fastrpc node).
 *   the answer: { u64 ctx; i32 retval; ... } (16 or 32 bytes).
 *   attach: handle 1, method 0, in: u32 client id.   remotectl (handle 0) open: method 0, name -> handle.
 *   adsp_default_listener (opened by name) register: method 0.   adsp_listener (handle 3): init2 method 3;
 *   next2 method 4 (in: ctx, result, our answer's out buffers; out: the next request's ctx, handle, sc, in buffers).
 *   interfaces: the "IDL interp4" rule -- words, and the length of each sequence, in the first buffer; each sequence its
 *   own buffer; outputs the same way. A request's / answer's buffers travel in one blob: per buffer u32 length, zeros
 *   to 8-byte alignment (from the blob's start), the bytes.
 *   Our handles for the DSP: 0 localctl (open by name), 1 apps_std (files), 2 apps_mem (answered "unsupported").
 *
 * The memory: 2 MB of ours behind IOVA 0x10400000 (slot 130 of the touch screen's SMMU bank -- the one bank this system
 * gives us, shared as the speakers share it; touch 0x100000, speakers 0x10000000, Wi-Fi 0x20000000, camera 0x3c000000).
 */
#include <kern/sched_prim.h>

#define FRPC_IOVA               0x10400000ULL
#define FRPC_BYTES              (2u << 20)
#define FRPC_SESSION            5ull            /* compute-cb@3, reg 5 */
/*
 * The session in the address: at bit 56, not 32 -- the tree's qcom,dsp-iova-format = <1> (dsp-kernel lnx.3.4:
 * SID_POS_IN_IOVA 56, RECONSTRUCT_IOVA_FROM_SID_PA). With << 32 the DSP answered AEE_EBADSID (0x80000421), 12-02.
 */
#define FRPC_DSP(iova)          ((uint64_t)(iova) | FRPC_SESSION << 56)
#define FRPC_PD                 2u              /* FASTRPC_SENSORS_PD */
#define FRPC_CLIENT             1u              /* our "process" id for the DSP: 1..255 (adsprpc MAX_FRPC_TGID; 0x100 was refused
	                                         * 12-02 with AEE_EBADSID 0x80000421, "invalid subscriber ID") */
#define FRPC_SC(m, in, out)     ((uint32_t)((m) & 0x1f) << 24 | (uint32_t)((in) & 0xff) << 16 | (uint32_t)((out) & 0xff) << 8)
#define FRPC_SC_METHOD(sc)      (((sc) >> 24) & 0x1f)
#define FRPC_SC_IN(sc)          (((sc) >> 16) & 0xff)
#define FRPC_SC_OUT(sc)         (((sc) >> 8) & 0xff)

#define AEE_EFAILED             1u
#define AEE_ENOMEMORY           2u
#define AEE_EBADPARM            14u
#define AEE_EUNSUPPORTED        20u
#define AEE_ENOSUCH             39u
#define AEE_EOUTOFHANDLES       45u

struct frpc_msg {
	uint32_t pid, tid;
	uint64_t ctx;
	uint32_t handle, sc;
	uint64_t addr, size;
};

struct frpc_buf {
	void *p;
	uint32_t len;
};

static uint32_t frpc_level;
static volatile bool frpc_settled;              /* the hub has been served and gone quiet (ssc_sm8850.h waits for it) */
static vm_offset_t frpc_mem;                    /* our 2 MB, at FRPC_IOVA for the DSP */
static LCK_MTX_DECLARE(frpc_lock, &adsp_lock_group);
static struct {
	volatile bool there;
	uint64_t ctx;
	int32_t retval;
	uint32_t flags, length;
} frpc_rsp;
static uint16_t frpc_seq;
static uint32_t frpc_calls, frpc_answers, frpc_stray;

/* ---- what is said: through ssc_sm8850.h's keeper, so it is said again at the end of the ssc= probe ---- */
#define frpc_say(...) ssc_say(__VA_ARGS__)

/* the link's thread: an answer on "fastrpcglink-apps-dsp" */
static void
frpc_input(const uint8_t *data, uint32_t length)
{
	uint64_t ctx = 0;
	int32_t retval = 0;
	uint32_t flags = 0;

	if (length < 12) {
		frpc_stray++;
		return;
	}
	memcpy(&ctx, data, 8);
	memcpy(&retval, data + 8, 4);
	if (length >= 16) {
		memcpy(&flags, data + 12, 4);
	}
	if (flags == 1 || flags == 2 || flags == 4) {   /* early response, early signal, status: not the answer itself */
		frpc_stray++;
		return;
	}
	frpc_rsp.ctx = ctx;
	frpc_rsp.retval = retval;
	frpc_rsp.flags = flags;
	frpc_rsp.length = length;
	frpc_answers++;
	__asm__ volatile ("dmb ish" ::: "memory");
	frpc_rsp.there = true;
	thread_wakeup((event_t)&frpc_rsp);
}

/* ---- the SMMU: our 2 MB at FRPC_IOVA for the sensors PD's streams ---- */

static uint32_t frpc_groups[2] = { ~0u, ~0u };

static bool
frpc_smmu_on(void)
{
	static const uint32_t streams[2][2] = { { 0x1005, 0x80 }, { 0x1045, 0x20 } };
	vm_offset_t l3 = 0, smmu;
	uint64_t *table;
	uint32_t bank = 0, groups;
	bool shared = false;

	if (kmem_alloc(kernel_map, &frpc_mem, FRPC_BYTES, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS ||
	    kmem_alloc(kernel_map, &l3, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		frpc_say("frpc: no memory for the DSP's buffer\n");
		return false;
	}
	table = (uint64_t *)l3;
	for (uint32_t off = 0; off < FRPC_BYTES; off += 0x1000) {
		/* as the speakers' (play_smmu_on): page, attribute 0, read/write, inner shareable, access flag */
		table[off >> 12] = kvtophys(frpc_mem + off) | 3 | 1u << 6 | 3u << 8 | 1u << 10;
	}
	flush_dcache64((addr64_t)l3, 4096, FALSE);
	settle();
	for (unsigned tries = 0; tries < 300 && !(shared = hakios_touch_smmu_share(FRPC_IOVA, kvtophys(l3), &bank)); tries++) {
		sleep_ms(100);
	}
	if (!shared) {
		frpc_say("frpc: the touch screen's SMMU bank is not set up after 30 s (touchscreen=1?): no FastRPC\n");
		return false;
	}
	smmu = ml_io_map(PLAY_SMMU_PHYS, 0x2000);
	groups = rd(smmu + 0x20) & 0xff;
	for (unsigned s = 0; s < 2; s++) {
		uint32_t g = play_smmu_group(smmu, groups, streams[s][0], s == 1 ? frpc_groups[0] : groups);

		if (g == groups) {
			frpc_say("frpc: the SMMU has no free match group for stream %#x\n", streams[s][0]);
			return false;
		}
		frpc_say("frpc: SMMU: stream %#x (mask %#x) -> group %u (it had SMR %#x S2CR %#x)\n", streams[s][0], streams[s][1], g,
		    rd(smmu + 0x800 + 4 * g), rd(smmu + 0xc00 + 4 * g));
		wr(smmu + 0xc00 + 4 * g, bank);
		wr(smmu + 0x800 + 4 * g, 1u << 31 | streams[s][1] << 16 | streams[s][0]);
		frpc_groups[s] = g;
	}
	frpc_say("frpc: SMMU: the touch screen's bank %u shared: our 2 MB at IOVA %#llx, for the DSP %#llx\n", bank, FRPC_IOVA,
	    FRPC_DSP(FRPC_IOVA));
	return true;
}

/* ---- a call to the DSP ---- */

#define FRPC_META(n)            (40u * (n) + 8u * 16 + 4u * 64 + 4u + 60u)
#define FRPC_ALIGN(x)           (((x) + 127u) & ~127u)

/*
 * One call: nin buffers in, nout out (sizes as given; the DSP's own length for each out buffer comes back in its len).
 * 0 and *retval when answered; else an errno. timeout_ms 0: wait as long as the link is up.
 */
static int
frpc_invoke(uint32_t handle, uint32_t sc, struct frpc_buf *bufs, bool kernel, uint32_t timeout_ms, int32_t *retval)
{
	unsigned nin = FRPC_SC_IN(sc), nout = FRPC_SC_OUT(sc), n = nin + nout;
	uint8_t *base = (uint8_t *)frpc_mem;
	uint64_t *rpra = (uint64_t *)base;
	uint32_t *list = (uint32_t *)(base + 16u * n);
	uint64_t *pages = (uint64_t *)(base + 24u * n);
	uint32_t at = FRPC_ALIGN(FRPC_META(n)), offs[32];
	struct frpc_msg msg;
	uint64_t began = now_us();
	int error;

	if (n > 32) {
		return EINVAL;
	}
	lck_mtx_lock(&frpc_lock);
	bzero(base, at);
	for (unsigned i = 0; i < n; i++) {
		uint32_t len = bufs[i].len;

		at = FRPC_ALIGN(at);
		offs[i] = at;
		if (at + len > FRPC_BYTES) {
			lck_mtx_unlock(&frpc_lock);
			return E2BIG;
		}
		rpra[2 * i] = len ? FRPC_IOVA + at : 0;
		rpra[2 * i + 1] = len;
		list[2 * i] = len ? 1 : 0;
		list[2 * i + 1] = i;
		if (len) {
			uint64_t first = (FRPC_IOVA + at) & ~0xfffull, last = (FRPC_IOVA + at + len - 1) & ~0xfffull;

			pages[2 * i] = FRPC_DSP(first);
			pages[2 * i + 1] = last - first + 0x1000;
			if (i < nin) {
				memcpy(base + at, bufs[i].p, len);
			} else {
				bzero(base + at, len);
			}
		}
		at += len;
	}
	flush_dcache64((addr64_t)frpc_mem, at, FALSE);
	bzero(&msg, sizeof(msg));
	msg.pid = kernel ? 0 : FRPC_CLIENT;
	msg.tid = FRPC_CLIENT;
	frpc_seq = (uint16_t)((frpc_seq + 1) & 0xff);
	msg.ctx = (uint64_t)frpc_seq << 8 | FRPC_PD;
	msg.handle = handle;
	msg.sc = sc;
	msg.addr = FRPC_DSP(FRPC_IOVA);
	msg.size = (at + 0xfffu) & ~0xfffu;
	frpc_rsp.there = false;
	error = glink_send(&glink.channel[CHANNEL_FASTRPC], &msg, sizeof(msg));
	frpc_calls++;
	if (error != 0) {
		lck_mtx_unlock(&frpc_lock);
		return error;
	}
	for (;;) {
		if (frpc_rsp.there) {
			if ((frpc_rsp.ctx & 0xff00) == (msg.ctx & 0xff00)) {
				break;
			}
			frpc_stray++;
			frpc_rsp.there = false;
		}
		if (!link_runs || !glink.channel[CHANNEL_FASTRPC].open) {
			lck_mtx_unlock(&frpc_lock);
			return ECONNRESET;
		}
		if (timeout_ms != 0 && now_us() - began > (uint64_t)timeout_ms * 1000) {
			lck_mtx_unlock(&frpc_lock);
			return ETIMEDOUT;
		}
		/* (an answer that came between the look above and the wait costs at most the 100 ms) */
		assert_wait_timeout((event_t)&frpc_rsp, THREAD_UNINT, frpc_rsp.there ? 1 : 100, NSEC_PER_MSEC);
		thread_block(THREAD_CONTINUE_NULL);
	}
	*retval = frpc_rsp.retval;
	flush_dcache64((addr64_t)frpc_mem, at, FALSE);
	for (unsigned i = nin; i < n; i++) {
		uint32_t len = (uint32_t)MIN(rpra[2 * i + 1], (uint64_t)bufs[i].len);

		memcpy(bufs[i].p, base + offs[i], len);
		bufs[i].len = len;
	}
	lck_mtx_unlock(&frpc_lock);
	return 0;
}

/* ---- the files: the pack (read once), and what the hub writes, in memory ---- */

struct frpc_file {
	const char *path;               /* the DSP's (the pack's index, or ours) */
	const uint8_t *data;
	uint32_t size, cap;
	bool dir, ours, gone;           /* ours: written here (data is kalloc'd, cap bytes) */
};

#define FRPC_FILES              1536u
static struct frpc_file frpc_files[FRPC_FILES];
static unsigned frpc_file_count;
static uint8_t *frpc_pack;
static uint64_t frpc_pack_size;
static uint32_t frpc_written_bytes;

static bool
frpc_pack_load(void)
{
	vfs_context_t context = vfs_context_kernel();
	vnode_t vnode = NULLVP;
	struct vnode_attr attributes;
	int left = 0, error;
	char *line, *end;
	const uint8_t *blob;

	for (unsigned waited = 0; vnode_lookup("/hakios/share/sensors.pack", 0, &vnode, context) != 0; waited++) {
		if (waited >= 120) {
			frpc_say("frpc: no /hakios/share/sensors.pack after 2 min: no files for the hub\n");
			return false;
		}
		sleep_ms(1000);
	}
	VATTR_INIT(&attributes);
	VATTR_WANTED(&attributes, va_data_size);
	if (vnode_getattr(vnode, &attributes, context) != 0 || attributes.va_data_size < 32 || attributes.va_data_size > (16u << 20)) {
		vnode_put(vnode);
		frpc_say("frpc: the pack has no size this takes\n");
		return false;
	}
	frpc_pack_size = attributes.va_data_size;
	frpc_pack = kalloc_data(frpc_pack_size + 1, Z_WAITOK | Z_ZERO);
	if (frpc_pack == NULL) {
		vnode_put(vnode);
		return false;
	}
	error = vn_rdwr(UIO_READ, vnode, (caddr_t)frpc_pack, (int)frpc_pack_size, 0, UIO_SYSSPACE, 0, vfs_context_ucred(context),
	    &left, vfs_context_proc(context));
	vnode_put(vnode);
	if (error != 0 || left != 0 || strncmp((const char *)frpc_pack, "HAKIOS-SENSORS-PACK 1\n", 22) != 0) {
		frpc_say("frpc: the pack could not be read (%d, %d left) or is not one\n", error, left);
		return false;
	}
	/* the index: lines, each turned into a C string where it is; the blob after ".\n" */
	end = strnstr((char *)frpc_pack, "\n.\n", (size_t)frpc_pack_size);
	if (end == NULL) {
		frpc_say("frpc: the pack's index has no end\n");
		return false;
	}
	blob = (const uint8_t *)end + 3;
	for (line = (char *)frpc_pack + 22; line < end + 1 && frpc_file_count < FRPC_FILES;) {
		char *nl = strchr(line, '\n');
		struct frpc_file *f = &frpc_files[frpc_file_count];

		if (nl == NULL) {
			break;
		}
		*nl = 0;
		if (line[0] == 'd' && line[1] == ' ') {
			bzero(f, sizeof(*f));
			f->path = line + 2;
			f->dir = true;
			frpc_file_count++;
		} else if (line[0] == 'f' && line[1] == ' ') {
			char *p = line + 2, *q;
			unsigned long size = strtoul(p, &q, 10), offset = q ? strtoul(q + 1, &p, 10) : 0;

			if (p != NULL && *p == ' ' && blob + offset + size <= frpc_pack + frpc_pack_size) {
				bzero(f, sizeof(*f));
				f->path = p + 1;
				f->data = blob + offset;
				f->size = (uint32_t)size;
				frpc_file_count++;
			}
		}
		line = nl + 1;
	}
	frpc_say("frpc: the pack: %u directories and files, %llu bytes\n", frpc_file_count, frpc_pack_size);
	return frpc_file_count != 0;
}

/* the DSP's path as the pack has it: "/a/./b/../c" made plain; /mnt/vendor/persist -> /persist, /system/vendor -> /vendor */
static bool
frpc_path(const char *in, char *out, size_t size)
{
	size_t len = 0;
	const char *p = in;

	if (in == NULL || *p != '/') {
		return false;
	}
	out[0] = 0;
	while (*p) {
		const char *seg;
		size_t sl;

		while (*p == '/') {
			p++;
		}
		if (*p == 0) {
			break;
		}
		seg = p;
		while (*p && *p != '/') {
			p++;
		}
		sl = (size_t)(p - seg);
		if (sl == 1 && seg[0] == '.') {
			continue;
		}
		if (sl == 2 && seg[0] == '.' && seg[1] == '.') {
			while (len > 0 && out[len - 1] != '/') {
				len--;
			}
			if (len > 0) {
				len--;
			}
			out[len] = 0;
			continue;
		}
		if (len + 1 + sl + 1 > size) {
			return false;
		}
		out[len++] = '/';
		memcpy(out + len, seg, sl);
		len += sl;
		out[len] = 0;
	}
	if (len == 0) {
		strlcpy(out, "/", size);
	}
	if (strncmp(out, "/mnt/vendor/persist", 19) == 0 && (out[19] == 0 || out[19] == '/')) {
		memmove(out, out + 11, strlen(out + 11) + 1);
	} else if (strncmp(out, "/system/vendor", 14) == 0 && (out[14] == 0 || out[14] == '/')) {
		memmove(out, out + 7, strlen(out + 7) + 1);
	}
	return true;
}

static struct frpc_file *
frpc_find(const char *path)
{
	struct frpc_file *found = NULL;

	for (unsigned i = 0; i < frpc_file_count; i++) {
		if (!frpc_files[i].gone && strcmp(frpc_files[i].path, path) == 0) {
			found = &frpc_files[i];         /* (the last: what was written here comes after the pack's) */
		}
	}
	return found;
}

static bool
frpc_writable(const char *path)
{
	return strncmp(path, "/persist/", 9) == 0;
}

/* a file of ours at path (written here), the pack's one (if any) given up for it; NULL when there is no room */
static struct frpc_file *
frpc_make(const char *path, bool dir)
{
	struct frpc_file *old = frpc_find(path), *f;
	char *name;

	if (frpc_file_count >= FRPC_FILES || frpc_written_bytes > (8u << 20)) {
		return NULL;
	}
	name = kalloc_data(strlen(path) + 1, Z_WAITOK);
	if (name == NULL) {
		return NULL;
	}
	strlcpy(name, path, strlen(path) + 1);
	f = &frpc_files[frpc_file_count++];
	bzero(f, sizeof(*f));
	f->path = name;
	f->dir = dir;
	f->ours = true;
	if (old != NULL) {
		old->gone = true;
	}
	return f;
}

static bool
frpc_grow(struct frpc_file *f, uint32_t need)
{
	uint8_t *bigger;
	uint32_t cap;

	if (need <= f->cap) {
		return true;
	}
	cap = MAX(need, 2 * f->cap);
	cap = MAX(cap, 256u);
	bigger = kalloc_data(cap, Z_WAITOK | Z_ZERO);
	if (bigger == NULL) {
		return false;
	}
	if (f->size) {
		memcpy(bigger, f->data, f->size);
	}
	if (f->ours && f->cap) {
		uint8_t *old = __DECONST(uint8_t *, f->data);

		kfree_data(old, f->cap);
	}
	frpc_written_bytes += cap - f->cap;
	f->data = bigger;
	f->cap = cap;
	f->ours = true;
	return true;
}

/* ---- apps_std, the DSP's file calls ---- */

#define FRPC_OPEN               64u
#define FRPC_DIRS               16u
#define FRPC_HANDLE             0x100u

static struct {
	struct frpc_file *file;
	uint32_t pos;
	bool used, eof;
} frpc_open[FRPC_OPEN];

static struct {
	const char **names;
	unsigned n, at;
	bool used;
} frpc_dirs[FRPC_DIRS];

static struct {
	uint32_t opens, opens_missing, reads, read_bytes, writes, write_bytes, dirs, stats, prints, errors, unsupported;
	uint64_t last_us;
} frpc_count;

static unsigned frpc_said_missing, frpc_said_prints, frpc_said_other;

static struct frpc_file *
frpc_handle_file(uint32_t h)
{
	return h >= FRPC_HANDLE && h < FRPC_HANDLE + FRPC_OPEN && frpc_open[h - FRPC_HANDLE].used ? frpc_open[h - FRPC_HANDLE].file : NULL;
}

/* a string argument: buffer b, which must end in its zero */
static const char *
frpc_cstr(const struct frpc_buf *b)
{
	return b->len != 0 && ((const char *)b->p)[b->len - 1] == 0 ? b->p : NULL;
}

static uint32_t
frpc_fopen(const char *name, const char *mode, uint32_t *h)
{
	char path[256];
	struct frpc_file *f;
	bool write = mode != NULL && (mode[0] == 'w' || mode[0] == 'a' || strchr(mode, '+') != NULL);
	unsigned i;

	if (name == NULL || mode == NULL || !frpc_path(name, path, sizeof(path))) {
		return AEE_EBADPARM;
	}
	f = frpc_find(path);
	if (write && !frpc_writable(path)) {
		if (frpc_said_other++ < 40) {
			frpc_say("frpc: fopen %s \"%s\": REFUSED (writes only under /persist)\n", name, mode);
		}
		return 13;      /* EACCES */
	}
	if (!write && (f == NULL || f->dir)) {
		frpc_count.opens_missing++;
		if (frpc_said_missing++ < 60) {
			frpc_say("frpc: fopen %s: NOT IN THE PACK\n", name);
		}
		return 2;       /* ENOENT */
	}
	if (write && (mode[0] == 'w' || f == NULL || !f->ours)) {
		struct frpc_file *old = f;

		f = frpc_make(path, false);
		if (f == NULL) {
			return AEE_ENOMEMORY;
		}
		if (old != NULL && mode[0] != 'w' && old->size) {      /* (a/r+: what was there first) */
			if (!frpc_grow(f, old->size)) {
				return AEE_ENOMEMORY;
			}
			memcpy(__DECONST(uint8_t *, f->data), old->data, old->size);
			f->size = old->size;
		}
	}
	for (i = 0; i < FRPC_OPEN && frpc_open[i].used; i++) {
	}
	if (i == FRPC_OPEN) {
		return AEE_EOUTOFHANDLES;
	}
	frpc_open[i].used = true;
	frpc_open[i].file = f;
	frpc_open[i].pos = mode[0] == 'a' ? f->size : 0;
	frpc_open[i].eof = false;
	*h = FRPC_HANDLE + i;
	frpc_count.opens++;
	return 0;
}

static int
frpc_rank(const char *n)
{
	size_t l = strlen(n);

	return strnstr(n, "tcs3760", l) ? 0 : strnstr(n, "icm4x6xx", l) ? 1 : strncmp(n, "sns_", 4) == 0 ? 2 : 3;
}

static uint32_t
frpc_opendir(const char *name, uint64_t *h)
{
	char path[256];
	size_t pl;
	unsigned d, n = 0;
	const char **names;
	struct frpc_file *self;

	if (name == NULL || !frpc_path(name, path, sizeof(path))) {
		return AEE_EBADPARM;
	}
	self = frpc_find(path);
	if (strcmp(path, "/") != 0 && (self == NULL || !self->dir)) {
		if (frpc_said_missing++ < 60) {
			frpc_say("frpc: opendir %s: NOT IN THE PACK\n", name);
		}
		return 2;
	}
	for (d = 0; d < FRPC_DIRS && frpc_dirs[d].used; d++) {
	}
	if (d == FRPC_DIRS) {
		return AEE_EOUTOFHANDLES;
	}
	names = kalloc_data(sizeof(*names) * FRPC_FILES, Z_WAITOK | Z_ZERO);
	if (names == NULL) {
		return AEE_ENOMEMORY;
	}
	pl = strcmp(path, "/") == 0 ? 0 : strlen(path);
	for (unsigned i = 0; i < frpc_file_count; i++) {
		const char *p = frpc_files[i].path, *rest;

		if (frpc_files[i].gone || strncmp(p, path, pl) != 0 || p[pl] != '/' || p[pl + 1] == 0) {
			continue;
		}
		rest = p + pl + 1;
		if (strchr(rest, '/') != NULL) {
			continue;       /* not directly in it */
		}
		/* in order: the sensors the hub needs first (redfin r24a), then by name (insertion) */
		unsigned k = n++;

		while (k > 0 && (frpc_rank(names[k - 1]) > frpc_rank(rest) ||
		    (frpc_rank(names[k - 1]) == frpc_rank(rest) && strcmp(names[k - 1], rest) > 0))) {
			names[k] = names[k - 1];
			k--;
		}
		names[k] = rest;
	}
	frpc_dirs[d].used = true;
	frpc_dirs[d].names = names;
	frpc_dirs[d].n = n;
	frpc_dirs[d].at = 0;
	*h = FRPC_HANDLE + d;
	frpc_count.dirs++;
	if (frpc_said_other++ < 40) {
		frpc_say("frpc: opendir %s: %u entries\n", name, n);
	}
	return 0;
}

static uint32_t
frpc_stat(const char *name, uint8_t *out)
{
	char path[256];
	struct frpc_file *f;
	uint64_t ino = 1469598103934665603ull, size;
	uint32_t mode;
	int64_t when = 1230768000;      /* 2009-01-01, as Android's build has its files */

	if (name == NULL || !frpc_path(name, path, sizeof(path))) {
		return AEE_EBADPARM;
	}
	f = strcmp(path, "/") == 0 ? NULL : frpc_find(path);
	if (f == NULL && strcmp(path, "/") != 0) {
		if (frpc_said_missing++ < 60) {
			frpc_say("frpc: stat %s: NOT IN THE PACK\n", name);
		}
		return 2;
	}
	for (const char *c = path; *c; c++) {
		ino = (ino ^ (uint8_t)*c) * 1099511628211ull;
	}
	mode = f == NULL || f->dir ? 040755 : 0100644;
	size = f == NULL || f->dir ? 4096 : f->size;
	/* tsz, dev, ino (u64); mode, nlink (u32); rdev, size, atime, atimensec, mtime, mtimensec, ctime, ctimensec (u64) */
	bzero(out, 96);
	memcpy(out + 16, &ino, 8);
	memcpy(out + 24, &mode, 4);
	memcpy(out + 28, &(uint32_t){ 1 }, 4);
	memcpy(out + 40, &size, 8);
	memcpy(out + 48, &when, 8);
	memcpy(out + 64, &when, 8);
	memcpy(out + 80, &when, 8);
	frpc_count.stats++;
	return 0;
}

/*
 * One request of the DSP to us: handle, sc, its in buffers; our out buffers made here (sizes from the method), into
 * outs[] (kalloc'd; freed by the caller). The result: 0, or an error for the DSP.
 */
static uint32_t
frpc_serve(uint32_t handle, uint32_t sc, struct frpc_buf *in, unsigned nin, struct frpc_buf *outs, unsigned nout)
{
	uint32_t method = FRPC_SC_METHOD(sc), w0 = 0, w1 = 0, w2 = 0;
	uint64_t q0 = 0;

#define OUT(i, n) do { if ((i) >= nout) return AEE_EBADPARM; outs[i].len = (n); outs[i].p = kalloc_data((n) ? (n) : 1, Z_WAITOK | Z_ZERO); \
	if (outs[i].p == NULL) return AEE_ENOMEMORY; } while (0)
#define IN(i) ((i) < nin ? &in[i] : NULL)
	if (method == 31 && nin > 0 && in[0].len >= 4) {
		memcpy(&method, in[0].p, 4);    /* (an extended method number: none of ours) */
	}
	if (nin > 0 && in[0].len >= 4) {
		memcpy(&w0, in[0].p, 4);
	}
	if (nin > 0 && in[0].len >= 8) {
		memcpy(&w1, (uint8_t *)in[0].p + 4, 4);
		memcpy(&q0, in[0].p, 8);
	}
	if (nin > 0 && in[0].len >= 12) {
		memcpy(&w2, (uint8_t *)in[0].p + 8, 4);
	}
	frpc_count.last_us = now_us();

	if (handle == 0) {                      /* localctl: open (0) / close (1) of our interfaces by name */
		if (method == 0 && nin >= 2 && nout >= 2) {
			const char *name = frpc_cstr(&in[1]);
			uint32_t r[2] = { 0, 0 };

			OUT(0, 8);
			OUT(1, w1);
			if (name != NULL && strcmp(name, "apps_std") == 0) {
				r[0] = 1;
			} else if (name != NULL && strcmp(name, "apps_mem") == 0) {
				r[0] = 2;
			} else if (name != NULL && strcmp(name, "remotectl") == 0) {
				r[0] = 0;
			} else {
				r[1] = (uint32_t)-5;
				memcpy(outs[0].p, r, 8);
				frpc_say("frpc: the DSP opens our \"%s\": we have none\n", name ? name : "?");
				return (uint32_t)-5;
			}
			memcpy(outs[0].p, r, 8);
			frpc_say("frpc: the DSP opens our \"%s\": handle %u\n", name, r[0]);
			return 0;
		}
		if (method == 1 && nout >= 2) {
			OUT(0, 4);
			OUT(1, w1);
			return 0;
		}
		return AEE_EUNSUPPORTED;
	}
	if (handle == 2) {
		if (frpc_said_other++ < 40) {
			frpc_say("frpc: apps_mem method %u asked (%u in, %u out): unsupported\n", method, nin, nout);
		}
		frpc_count.unsupported++;
		return AEE_EUNSUPPORTED;
	}
	if (handle != 1) {
		frpc_count.unsupported++;
		return AEE_EUNSUPPORTED;
	}
	switch (method) {
	case 0: {                               /* fopen(name, mode) -> FILE */
		uint32_t h = 0, e;

		OUT(0, 4);
		e = frpc_fopen(IN(1) ? frpc_cstr(IN(1)) : NULL, IN(2) ? frpc_cstr(IN(2)) : NULL, &h);
		memcpy(outs[0].p, &h, 4);
		return e;
	}
	case 1: {                               /* freopen(FILE, name, mode) -> FILE */
		uint32_t h = 0, e;

		OUT(0, 4);
		if (frpc_handle_file(w0) != NULL) {
			frpc_open[w0 - FRPC_HANDLE].used = false;
		}
		e = frpc_fopen(IN(1) ? frpc_cstr(IN(1)) : NULL, IN(2) ? frpc_cstr(IN(2)) : NULL, &h);
		memcpy(outs[0].p, &h, 4);
		return e;
	}
	case 2:                                 /* fflush */
	case 23:                                /* fsync */
		return frpc_handle_file(w0) ? 0 : AEE_EBADPARM;
	case 3:                                 /* fclose */
		if (frpc_handle_file(w0) == NULL) {
			return AEE_EBADPARM;
		}
		frpc_open[w0 - FRPC_HANDLE].used = false;
		return 0;
	case 4: {                               /* fread(FILE) -> buf[w1], bytes, eof */
		struct frpc_file *f = frpc_handle_file(w0);
		uint32_t r[2], pos, got;

		if (f == NULL) {
			return AEE_EBADPARM;
		}
		OUT(0, 8);
		OUT(1, w1);
		pos = frpc_open[w0 - FRPC_HANDLE].pos;
		got = pos < f->size ? MIN(w1, f->size - pos) : 0;
		memcpy(outs[1].p, f->data + pos, got);
		frpc_open[w0 - FRPC_HANDLE].pos = pos + got;
		r[0] = got;
		r[1] = got < w1;
		memcpy(outs[0].p, r, 8);
		frpc_count.reads++;
		frpc_count.read_bytes += got;
		return 0;
	}
	case 5: {                               /* fwrite(FILE, buf) -> bytes, eof */
		struct frpc_file *f = frpc_handle_file(w0);
		uint32_t r[2] = { 0, 0 }, pos, len = IN(1) ? in[1].len : 0;

		if (f == NULL || !f->ours) {
			return AEE_EBADPARM;
		}
		OUT(0, 8);
		pos = frpc_open[w0 - FRPC_HANDLE].pos;
		if (!frpc_grow(f, pos + len)) {
			return AEE_ENOMEMORY;
		}
		memcpy(__DECONST(uint8_t *, f->data) + pos, in[1].p, len);
		f->size = MAX(f->size, pos + len);
		frpc_open[w0 - FRPC_HANDLE].pos = pos + len;
		r[0] = len;
		memcpy(outs[0].p, r, 8);
		frpc_count.writes++;
		frpc_count.write_bytes += len;
		return 0;
	}
	case 8: {                               /* ftell(FILE) -> pos */
		if (frpc_handle_file(w0) == NULL) {
			return AEE_EBADPARM;
		}
		OUT(0, 4);
		memcpy(outs[0].p, &frpc_open[w0 - FRPC_HANDLE].pos, 4);
		return 0;
	}
	case 9: {                               /* fseek(FILE, offset, whence) */
		struct frpc_file *f = frpc_handle_file(w0);
		int64_t to = (int32_t)w1;

		if (f == NULL) {
			return AEE_EBADPARM;
		}
		to += w2 == 1 ? frpc_open[w0 - FRPC_HANDLE].pos : w2 == 2 ? f->size : 0;
		if (to < 0) {
			return 22;      /* EINVAL */
		}
		frpc_open[w0 - FRPC_HANDLE].pos = (uint32_t)to;
		frpc_open[w0 - FRPC_HANDLE].eof = false;
		return 0;
	}
	case 10: {                              /* flen(FILE) -> u64 */
		struct frpc_file *f = frpc_handle_file(w0);
		uint64_t size;

		if (f == NULL) {
			return AEE_EBADPARM;
		}
		OUT(0, 8);
		size = f->size;
		memcpy(outs[0].p, &size, 8);
		return 0;
	}
	case 11:                                /* rewind */
		if (frpc_handle_file(w0) == NULL) {
			return AEE_EBADPARM;
		}
		frpc_open[w0 - FRPC_HANDLE].pos = 0;
		return 0;
	case 12: {                              /* feof(FILE) -> bool */
		struct frpc_file *f = frpc_handle_file(w0);
		uint32_t eof;

		if (f == NULL) {
			return AEE_EBADPARM;
		}
		OUT(0, 4);
		eof = frpc_open[w0 - FRPC_HANDLE].pos >= f->size;
		memcpy(outs[0].p, &eof, 4);
		return 0;
	}
	case 15: {                              /* print_string(text) */
		const char *s = IN(1) ? frpc_cstr(IN(1)) : NULL;

		frpc_count.prints++;
		if (frpc_said_prints++ < 60) {
			frpc_say("frpc: THE DSP SAYS: %.180s\n", s ? s : "(no text)");
		}
		return 0;
	}
	case 16: {                              /* getenv(name) -> value[w1], length */
		const char *name = IN(1) ? frpc_cstr(IN(1)) : NULL;

		if (frpc_said_other++ < 40) {
			frpc_say("frpc: getenv %s: none\n", name ? name : "?");
		}
		return AEE_ENOSUCH;
	}
	case 19: {                              /* fopen_with_env(env, delimiter, name, mode) -> FILE */
		const char *env = IN(1) ? frpc_cstr(IN(1)) : NULL, *name = IN(3) ? frpc_cstr(IN(3)) : NULL;
		uint32_t h = 0, e = 2;

		OUT(0, 4);
		if (name != NULL && name[0] == '/') {
			e = frpc_fopen(name, IN(4) ? frpc_cstr(IN(4)) : NULL, &h);
		} else if (frpc_said_missing++ < 60) {
			frpc_say("frpc: fopen_with_env $%s %s: no search path here\n", env ? env : "?", name ? name : "?");
		}
		memcpy(outs[0].p, &h, 4);
		return e;
	}
	case 22: {                              /* fileExists(name) -> u8 */
		char path[256];
		const char *name = IN(1) ? frpc_cstr(IN(1)) : NULL;
		uint8_t yes;

		OUT(0, 1);
		yes = name != NULL && frpc_path(name, path, sizeof(path)) && (strcmp(path, "/") == 0 || frpc_find(path) != NULL);
		*(uint8_t *)outs[0].p = yes;
		if (!yes && frpc_said_missing++ < 60) {
			frpc_say("frpc: fileExists %s: no\n", name ? name : "?");
		}
		return 0;
	}
	case 24: {                              /* fremove(name) */
		char path[256];
		struct frpc_file *f;
		const char *name = IN(1) ? frpc_cstr(IN(1)) : NULL;

		if (name == NULL || !frpc_path(name, path, sizeof(path)) || !frpc_writable(path)) {
			return 13;
		}
		if ((f = frpc_find(path)) == NULL) {
			return 2;
		}
		f->gone = true;
		return 0;
	}
	case 26: {                              /* opendir(name) -> DIR */
		uint64_t h = 0;
		uint32_t e;

		OUT(0, 8);
		e = frpc_opendir(IN(1) ? frpc_cstr(IN(1)) : NULL, &h);
		memcpy(outs[0].p, &h, 8);
		return e;
	}
	case 27: {                              /* closedir(DIR) */
		uint64_t d = q0 - FRPC_HANDLE;

		if (q0 < FRPC_HANDLE || d >= FRPC_DIRS || !frpc_dirs[d].used) {
			return AEE_EBADPARM;
		}
		kfree_data(frpc_dirs[d].names, sizeof(*frpc_dirs[d].names) * FRPC_FILES);
		frpc_dirs[d].used = false;
		return 0;
	}
	case 28: {                              /* readdir(DIR) -> ino, name[256], eof */
		uint64_t d = q0 - FRPC_HANDLE;
		uint8_t *r;

		if (q0 < FRPC_HANDLE || d >= FRPC_DIRS || !frpc_dirs[d].used) {
			return AEE_EBADPARM;
		}
		OUT(0, 264);
		r = outs[0].p;
		if (frpc_dirs[d].at >= frpc_dirs[d].n) {
			r[260] = 1;
		} else {
			const char *name = frpc_dirs[d].names[frpc_dirs[d].at++];
			uint32_t ino = frpc_dirs[d].at + 2;

			memcpy(r, &ino, 4);
			strlcpy((char *)r + 4, name, 255);
		}
		return 0;
	}
	case 29: {                              /* mkdir(name, mode) */
		char path[256];
		const char *name = IN(1) ? frpc_cstr(IN(1)) : NULL;
		struct frpc_file *f;

		if (name == NULL || !frpc_path(name, path, sizeof(path)) || !frpc_writable(path)) {
			return 13;
		}
		if ((f = frpc_find(path)) != NULL) {
			return f->dir ? 0 : 17;         /* (EEXIST for a file) */
		}
		return frpc_make(path, true) ? 0 : AEE_ENOMEMORY;
	}
	case 31: {                              /* stat(name) -> 13 fields, 96 bytes */
		OUT(0, 96);
		return frpc_stat(IN(1) ? frpc_cstr(IN(1)) : NULL, outs[0].p);
	}
	case 32: {                              /* ftrunc(FILE, length) */
		struct frpc_file *f = frpc_handle_file(w0);

		if (f == NULL || !f->ours) {
			return AEE_EBADPARM;
		}
		if (w1 > f->size && !frpc_grow(f, w1)) {
			return AEE_ENOMEMORY;
		}
		f->size = w1;
		return 0;
	}
	case 33: {                              /* frename(from, to) */
		char from[256], to[256];
		struct frpc_file *f, *g;

		if (!IN(2) || !frpc_path(frpc_cstr(&in[1]), from, sizeof(from)) || !frpc_path(frpc_cstr(&in[2]), to, sizeof(to)) ||
		    !frpc_writable(from) || !frpc_writable(to)) {
			return 13;
		}
		if ((f = frpc_find(from)) == NULL) {
			return 2;
		}
		g = frpc_make(to, f->dir);
		if (g == NULL) {
			return AEE_ENOMEMORY;
		}
		g->data = f->data;
		g->size = f->size;
		g->cap = f->ours ? f->cap : 0;
		g->ours = true;
		f->gone = true;
		f->cap = 0;
		return 0;
	}
	default:
		frpc_count.unsupported++;
		if (frpc_said_other++ < 40) {
			frpc_say("frpc: apps_std method %u (%u in, %u out): unsupported\n", method, nin, nout);
		}
		return AEE_EUNSUPPORTED;
	}
#undef OUT
#undef IN
}

/* ---- the listener: the DSP's requests, one after another ---- */

/* the request's in buffers out of next2's blob: per buffer u32 length, zeros to 8-byte alignment, the bytes */
static bool
frpc_blob_decode(const uint8_t *blob, uint32_t length, unsigned n, struct frpc_buf *bufs)
{
	uint32_t at = 0;

	for (unsigned i = 0; i < n; i++) {
		uint32_t len;

		if (at + 4 > length) {
			return false;
		}
		memcpy(&len, blob + at, 4);
		at += 4;
		if (len != 0 && (at & 7) != 0) {
			at = (at + 7) & ~7u;
		}
		if (at + len > length) {
			return false;
		}
		bufs[i].p = __DECONST(uint8_t *, blob + at);
		bufs[i].len = len;
		at += len;
	}
	return true;
}

static uint32_t
frpc_blob_encode(const struct frpc_buf *bufs, unsigned n, uint8_t *blob, uint32_t cap)
{
	uint32_t at = 0;

	for (unsigned i = 0; i < n; i++) {
		if (at + 4 + 8 + bufs[i].len > cap) {
			return 0;
		}
		memcpy(blob + at, &bufs[i].len, 4);
		at += 4;
		if (bufs[i].len != 0) {
			while (at & 7) {
				blob[at++] = 0;
			}
			memcpy(blob + at, bufs[i].p, bufs[i].len);
			at += bufs[i].len;
		}
	}
	return at;
}

#define FRPC_REQ_CAP            (256u << 10)
#define FRPC_ANS_CAP            (256u << 10)

static void
frpc_listen(void)
{
	uint8_t *req = kalloc_data(FRPC_REQ_CAP, Z_WAITOK | Z_ZERO), *ans = kalloc_data(FRPC_ANS_CAP, Z_WAITOK | Z_ZERO);
	uint32_t rctx = 0, result = 0xffffffff, ans_len = 0, served = 0, failures = 0;
	struct frpc_buf b[4], outs[16];
	unsigned nouts = 0;
	int32_t retval = 0;
	int error;

	if (req == NULL || ans == NULL) {
		return;
	}
	b[0].p = NULL;
	b[0].len = 0;
	error = frpc_invoke(3, FRPC_SC(3, 0, 0), b, false, 5000, &retval);
	frpc_say("frpc: adsp_listener init2: %s %d\n", error ? "NOT ANSWERED" : "answer", error ? error : retval);
	if (error != 0 || retval != 0) {
		return;
	}
	for (;;) {
		uint32_t prim_in[4] = { rctx, result, ans_len, FRPC_REQ_CAP }, prim_out[4] = { 0, 0, 0, 0 };
		struct frpc_buf ins[16];
		uint32_t handle, sc, inlen;

		b[0].p = prim_in;
		b[0].len = sizeof(prim_in);
		b[1].p = ans;
		b[1].len = ans_len;
		b[2].p = prim_out;
		b[2].len = sizeof(prim_out);
		b[3].p = req;
		b[3].len = FRPC_REQ_CAP;
		error = frpc_invoke(3, FRPC_SC(4, 2, 2), b, false, 0, &retval);
		for (unsigned i = 0; i < nouts; i++) {
			if (outs[i].p != NULL) {
				kfree_data(outs[i].p, outs[i].len ? outs[i].len : 1);
			}
		}
		nouts = 0;
		if (error != 0 || retval != 0) {
			frpc_say("frpc: next2: %s %d after %u requests: the listener ends\n", error ? "error" : "the DSP says", error ? error :
			    retval, served);
			break;
		}
		rctx = prim_out[0];
		handle = prim_out[1];
		sc = prim_out[2];
		inlen = prim_out[3];
		served++;
		ans_len = 0;
		if (inlen > FRPC_REQ_CAP || FRPC_SC_IN(sc) > 16 || FRPC_SC_OUT(sc) > 16 || (sc & 0xff) != 0 ||
		    !frpc_blob_decode(req, inlen, FRPC_SC_IN(sc), ins)) {
			result = AEE_EBADPARM;
			if (failures++ < 20) {
				frpc_say("frpc: request %u: handle %u sc %#x, %u bytes: not readable here\n", served, handle, sc, inlen);
			}
			continue;
		}
		bzero(outs, sizeof(outs));
		nouts = FRPC_SC_OUT(sc);
		result = frpc_serve(handle, sc, ins, FRPC_SC_IN(sc), outs, nouts);
		if (result == 0) {
			for (unsigned i = 0; i < nouts; i++) {
				if (outs[i].p == NULL) {
					outs[i].p = kalloc_data(1, Z_WAITOK | Z_ZERO);
					outs[i].len = 0;
				}
			}
			ans_len = frpc_blob_encode(outs, nouts, ans, FRPC_ANS_CAP);
		} else {
			frpc_count.errors++;
		}
		if (served % 200 == 0) {
			frpc_say("frpc: %u requests: %u opens (%u not in the pack), %u reads (%u bytes), %u writes (%u bytes), %u dirs, "
			    "%u stats, %u errors\n", served, frpc_count.opens, frpc_count.opens_missing, frpc_count.reads,
			    frpc_count.read_bytes, frpc_count.writes, frpc_count.write_bytes, frpc_count.dirs, frpc_count.stats,
			    frpc_count.errors);
		}
	}
	frpc_settled = true;
}

/* the hub quiet for 5 s after it was served something: ssc_sm8850.h's probe may look */
static void
frpc_watch_thread(__unused void *parameter, __unused wait_result_t result)
{
	for (unsigned s = 0; s < 600 && !frpc_settled; s++) {
		sleep_ms(1000);
		if (frpc_count.last_us != 0 && now_us() - frpc_count.last_us > 5000000ull) {
			frpc_say("frpc: the hub is quiet: %u opens (%u not in the pack), %u reads (%u bytes), %u writes (%u bytes), %u dirs, "
			    "%u stats, %u prints, %u errors, %u unsupported; %u calls, %u answers, %u stray\n", frpc_count.opens,
			    frpc_count.opens_missing, frpc_count.reads, frpc_count.read_bytes, frpc_count.writes, frpc_count.write_bytes,
			    frpc_count.dirs, frpc_count.stats, frpc_count.prints, frpc_count.errors, frpc_count.unsupported, frpc_calls,
			    frpc_answers, frpc_stray);
			frpc_settled = true;
		}
	}
	frpc_settled = true;
	thread_terminate(current_thread());
}

static bool
frpc_remotectl_open(const char *name, uint32_t *handle)
{
	uint32_t prim_in[2] = { (uint32_t)strlen(name) + 1, 256 }, prim_out[2] = { 0, 0 };
	char err[256] = "";
	struct frpc_buf b[4] = { { prim_in, 8 }, { __DECONST(char *, name), (uint32_t)strlen(name) + 1 }, { prim_out, 8 }, { err, 256 } };
	int32_t retval = 0;
	int error = frpc_invoke(0, FRPC_SC(0, 2, 2), b, false, 5000, &retval);

	err[255] = 0;
	frpc_say("frpc: remotectl open \"%s\": %s %d, handle %#x, dlerror %d%s%s\n", name, error ? "NOT ANSWERED" : "answer",
	    error ? error : retval, prim_out[0], (int)prim_out[1], err[0] ? ": " : "", err);
	*handle = prim_out[0];
	return error == 0 && retval == 0;
}

static void
frpc_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint32_t client = FRPC_CLIENT, listener = 0;
	struct frpc_buf b[4];
	int32_t retval = 0;
	int error;
	thread_t watch;

	if (!frpc_pack_load()) {
		goto out;
	}
	for (unsigned ms = 0; ms < 30000 && !glink.channel[CHANNEL_FASTRPC].open; ms += 100) {
		sleep_ms(100);
	}
	if (!glink.channel[CHANNEL_FASTRPC].open) {
		frpc_say("frpc: the DSP has not opened \"fastrpcglink-apps-dsp\" both ways in 30 s\n");
		goto out;
	}
	if (!frpc_smmu_on()) {
		goto out;
	}
	if (kernel_thread_start(frpc_watch_thread, NULL, &watch) == KERN_SUCCESS) {
		thread_deallocate(watch);
	}
	/* attach to the sensors PD: handle 1, method 0 (INIT_ATTACH), our id; pid 0 */
	b[0].p = &client;
	b[0].len = 4;
	error = frpc_invoke(1, FRPC_SC(0, 1, 0), b, true, 5000, &retval);
	frpc_say("frpc: attach to the sensors PD: %s %d\n", error ? "NOT ANSWERED" : "answer", error ? error : retval);
	if (error != 0 || retval != 0) {
		goto out;
	}
	if (frpc_remotectl_open("adsp_default_listener", &listener)) {
		b[0].p = NULL;
		b[0].len = 0;
		error = frpc_invoke(listener, FRPC_SC(0, 0, 0), b, false, 5000, &retval);
		frpc_say("frpc: adsp_default_listener register: %s %d\n", error ? "NOT ANSWERED" : "answer", error ? error : retval);
	}
	frpc_listen();
out:
	frpc_settled = true;
	thread_terminate(current_thread());
}

static void
frpc_start(void)
{
	thread_t thread;

	if (frpc_level == 0) {
		return;
	}
	if (kernel_thread_start(frpc_thread, NULL, &thread) != KERN_SUCCESS) {
		frpc_settled = true;
		return;
	}
	thread_deallocate(thread);
}
