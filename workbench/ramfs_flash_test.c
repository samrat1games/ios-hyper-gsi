/*
 * Host tests of /private/var's store on flash (fs/ramfs/ramfs_flash.h), as it is: the commits and the mount that reads
 * them back, the deltas among them (2026-12-15), and power lost at any write.
 *
 * ramfs.c's nodes and their helpers (from RAMFS_MAX_NAME to the include of ramfs_flash.h, cut out of the real file by
 * run.sh into ramfs_nodes.inc) and the whole of ramfs_flash.h are compiled here against stand-ins for the kernel's
 * calls; the device is memory, every write to it logged. The filesystem's own operations (create, write, rename ...)
 * live in its vnode operations, which are not here: this file does what they do to the nodes, through the same
 * helpers (ramfs_dir_add, ramfs_touch, ramfs_free_pages ...), so what they mark as changed is what the real ones mark.
 *
 * ramfs_flash.h's own includes (kern/thread.h, sys/sysctl.h) are empty files of run.sh's on the include path.
 *
 * Scenarios:
 *   random   thousands of random changes, commits of every kind between them, and after each round the device as it
 *            was at a random write (power lost there) mounted again: its tree must be the last commit that was down.
 *   chain    more deltas than RF_MAX_DELTAS: a full commit comes by itself, and the store reads back throughout.
 *   save     (by hand, with an image path) a random tree, unmounted (a full commit), the device and the tree's
 *            description written out; `load PATH` mounts such a device and compares. Built a second time against the
 *            files as they were before the deltas (-DRAMFS_OLD, their ramfs_nodes.inc and ramfs_flash.h on the include
 *            path), both ways were checked (2026-12-15): what the old code left mounts with the new one, and what the
 *            new one leaves at unmount mounts with the old.
 */
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/queue.h>
#include <sys/types.h>
#include <time.h>

/* ---- the kernel, stood in for ---- */

#define __unused                __attribute__((unused))
#define MIN(a, b)               ((a) < (b) ? (a) : (b))
#define MAX(a, b)               ((a) > (b) ? (a) : (b))
#define PAGE_SIZE               16384
#define PAGE_MASK               (PAGE_SIZE - 1)
#define MAXPATHLEN              1024
#define XATTR_MAXNAMELEN        127
#define PROTECTION_CLASS_D      4

enum vtype { VNON, VREG, VDIR, VBLK, VCHR, VLNK, VSOCK, VFIFO, VBAD };
typedef void *vnode_t;
typedef void *mount_t;
typedef int lck_rw_t;
typedef int lck_mtx_t;
typedef int zalloc_flags_t;
typedef int kern_return_t;
typedef int kma_flags_t;
typedef int vm_map_range_id_t;
typedef uintptr_t vm_offset_t;
typedef void *thread_t;
typedef int wait_result_t;
typedef uint64_t user_addr_t;

#define KERN_SUCCESS            0
#define KERN_FAILURE            5
#define KERN_NO_SPACE           3
#define Z_WAITOK                0
#define Z_ZERO                  0
#define Z_NOFAIL                0
#define KMA_NONE                0
#define KMA_KOBJECT             0
#define KMA_ZERO                0
#define KMA_NOPAGEWAIT          0
#define KMA_DATA                0
#define KMA_DATA_SHARED         0
#define VM_KERN_MEMORY_FILE     0
#define LCK_ATTR_NULL           NULL
#define PRIBIO                  16
#define USER_ADDR_NULL          ((user_addr_t)0)
enum { KMEM_RANGE_ID_FIRST = 1, KMEM_RANGE_ID_PTR_1, KMEM_RANGE_ID_IO, KMEM_RANGE_ID_DATA, KMEM_RANGE_ID_DATA_SHARED,
       KMEM_RANGE_ID_MAX = KMEM_RANGE_ID_DATA_SHARED };

#define KT_PICK(_1, _2, _3, name, ...)  name
#define kt2(type, flags)                ((type *)calloc(1, sizeof(type)))
#define kt3(type, n, flags)             ((type *)calloc((n), sizeof(type)))
#define kf2(type, p)                    free(p)
#define kf3(type, n, p)                 free(p)
#define kalloc_type(...)                KT_PICK(__VA_ARGS__, kt3, kt2, x)(__VA_ARGS__)
#define kfree_type(...)                 KT_PICK(__VA_ARGS__, kf3, kf2, x)(__VA_ARGS__)
#define kalloc_data(size, flags)        calloc(1, (size))
#define kfree_data(p, size)             free(p)
#define os_atomic_load(p, o)            (*(p))
#define os_atomic_inc(p, o)             (++*(p))
#define os_atomic_dec(p, o)             (--*(p))
#define LCK_GRP_DECLARE(name, str)      int name
#define lck_rw_init(l, g, a)            ((void)0)
#define lck_rw_destroy(l, g)            ((void)0)
#define lck_mtx_init(l, g, a)           ((void)0)
#define lck_mtx_destroy(l, g)           ((void)0)
#define lck_mtx_lock(l)                 ((void)0)
#define lck_mtx_unlock(l)               ((void)0)
#define TUNABLE(type, name, key, value) type name = (value)
#define SYSCTL_PROC(...)                extern int fake_unused_sysctl
#define CTLTYPE_INT 0
#define CTLFLAG_RW 0
#define CTLFLAG_LOCKED 0
#define OID_AUTO 0

struct vnode_attr {
	uint32_t va_mode, va_flags, va_dataprotect_class;
	uid_t va_uid;
	gid_t va_gid;
	struct timespec va_create_time, va_modify_time, va_access_time, va_change_time;
};
#define ALLPERMS                07777
#define VATTR_IS_ACTIVE(v, a)           0
#define VATTR_SET_SUPPORTED(v, a)       ((void)0)
struct mach_vm_range { uintptr_t min_address, max_address; };
struct sysctl_oid { int unused; };
struct sysctl_req { user_addr_t newptr; };

static uint64_t fake_clock = 1;
static void
nanotime(struct timespec *ts)
{
	fake_clock++;
	ts->tv_sec = (time_t)(1700000000 + fake_clock / 1000);
	ts->tv_nsec = (long)(fake_clock % 1000) * 1000;
}
static uint64_t mach_absolute_time(void) { return fake_clock; }
static void absolutetime_to_nanoseconds(uint64_t a, uint64_t *ns) { *ns = a; }

static struct mach_vm_range all_shared = { 0, ~(uintptr_t)0 };
static struct mach_vm_range *kmem_range(vm_map_range_id_t id) { (void)id; return &all_shared; }
static void *kernel_map;
static kern_return_t
kmem_alloc(void *map, vm_offset_t *addr, size_t size, int flags, int tag)
{
	void *p = aligned_alloc(PAGE_SIZE, size);

	(void)map; (void)flags; (void)tag;
	if (p == NULL) {
		return KERN_NO_SPACE;
	}
	memset(p, 0, size);
	*addr = (vm_offset_t)p;
	return KERN_SUCCESS;
}
static void kmem_free(void *map, vm_offset_t addr, size_t size) { (void)map; (void)size; free((void *)addr); }
unsigned int vm_page_free_count = 1u << 20;

static int sysctl_handle_int(struct sysctl_oid *o, int *v, int a, struct sysctl_req *r) { (void)o; (void)v; (void)a; (void)r; return 0; }
static kern_return_t kernel_thread_start(void (*fn)(void *, wait_result_t), void *arg, thread_t *th) { (void)fn; (void)arg; (void)th; return KERN_FAILURE; }
static void thread_deallocate(thread_t t) { (void)t; }
static int msleep(void *chan, lck_mtx_t *l, int pri, const char *w, struct timespec *ts) { (void)chan; (void)l; (void)pri; (void)w; (void)ts; return 0; }
static void wakeup(void *chan) { (void)chan; }

/* the device: memory, every write logged (offset, a copy) so the device as of any write can be made again */
#define DEV_BLOCKS      8192u           /* 128 MB */
static uint8_t *dev;
struct wlog { uint64_t off; size_t len; uint8_t *data; };
static struct wlog *wlog;
static size_t nwlog, wlog_cap;
static bool logging;
static uint64_t dev_writes;

int
hakios_vblk_rw(uint64_t off, void *data, size_t len, bool write)
{
	if (off + len > (uint64_t)DEV_BLOCKS * PAGE_SIZE) {
		return EIO;
	}
	if (!write) {
		memcpy(data, dev + off, len);
		return 0;
	}
	memcpy(dev + off, data, len);
	dev_writes++;
	if (logging) {
		if (nwlog == wlog_cap) {
			wlog_cap = wlog_cap ? 2 * wlog_cap : 1024;
			wlog = realloc(wlog, wlog_cap * sizeof(*wlog));
		}
		wlog[nwlog].off = off;
		wlog[nwlog].len = len;
		wlog[nwlog].data = malloc(len);
		memcpy(wlog[nwlog].data, data, len);
		nwlog++;
	}
	return 0;
}
uint64_t hakios_vblk_bytes(void) { return (uint64_t)DEV_BLOCKS * PAGE_SIZE; }
int hakios_vblk_flush(void) { return 0; }
int hakios_disk0_publish(uint64_t bytes) { (void)bytes; return 0; }
uint64_t hakios_ufs_store_first(void) { return 0; }
uint64_t hakios_ufs_store_bytes(void) { return 0; }
int hakios_ufs_store_rw(uint64_t o, void *d, size_t l, bool w) { (void)o; (void)d; (void)l; (void)w; return ENXIO; }

/* ---- ramfs.c's nodes and ramfs_flash.h ---- */

#pragma GCC diagnostic ignored "-Wformat"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wunused-parameter"
static bool quiet = true;
#define printf(...)     (quiet ? 0 : printf(__VA_ARGS__))
#include "ramfs_nodes.inc"
#include "ramfs_flash.h"

/* ---- a mount, as ramfs_mount() makes one ---- */

static struct ramfs_mount *
t_mount(int *error)
{
	struct ramfs_mount *rm = kalloc_type(struct ramfs_mount, Z_WAITOK);

	rm->rm_next_ino = RAMFS_ROOT_INO + 1;
	rm->rm_max_pages = 1u << 30;
	rm->rm_hash = kalloc_type(struct ramfs_node *, RAMFS_HASH_SIZE, Z_WAITOK);
#ifndef RAMFS_OLD
	TAILQ_INIT(&rm->rm_changed);
#endif
	rm->rm_root = ramfs_node_alloc(rm, VDIR, NULL);
	rm->rm_root->rn_ino = RAMFS_ROOT_INO;
	ramfs_hash_insert(rm, rm->rm_root);
#ifndef RAMFS_OLD
	ramfs_mark(rm->rm_root);                /* (as ramfs_mount) */
#endif
	rm->rm_root->rn_nlink = 2;
	rm->rm_root->rn_parent = rm->rm_root;
	rm->rm_nodes = 1;
	ramfs_flash_mount = NULL;               /* (a mount the test let go of without an unmount: power lost) */
	*error = ramfs_flash_open(rm, "vblk");
	return *error ? NULL : rm;
}

/* ---- what the vnode operations do to the nodes ---- */

static struct ramfs_node *
t_create(struct ramfs_mount *rm, struct ramfs_node *dir, const char *name, enum vtype type, const char *target)
{
	struct ramfs_node *node = ramfs_node_alloc(rm, type, NULL);

	node->rn_ino = rm->rm_next_ino++;
	ramfs_hash_insert(rm, node);
#ifndef RAMFS_OLD
	ramfs_mark(node);                       /* (as ramfs_make, under the mount lock) */
#endif
	rm->rm_nodes++;
	if (type == VDIR) {
		node->rn_nlink = 2;
		node->rn_parent = dir;
		dir->rn_nlink++;
	} else {
		node->rn_nlink = 1;
	}
	if (type == VLNK) {
		node->rn_size = strlen(target);
		node->rn_target = kalloc_data(node->rn_size + 1, Z_WAITOK);
		memcpy(node->rn_target, target, node->rn_size + 1);
	}
	ramfs_dir_add(dir, ramfs_dirent_alloc(name, strlen(name)), node);
	return node;
}

static void
t_grow(struct ramfs_node *node, uint64_t index)
{
	struct ramfs_mount *rm = node->rn_mount;
	uint64_t have = node->rn_nslots, want;
	void **slots;

	if (index < have) {
		return;
	}
	for (want = have ? have : 4; want <= index; want *= 2) {
	}
	slots = ramfs_slots_new(rm, want, Z_WAITOK);
	ramfs_slots_charge(rm, have, want);
	if (node->rn_pages != NULL) {
		ramfs_slots_copy(rm, slots, want, node, have);
		ramfs_slots_del(rm, node->rn_pages, have);
	}
	node->rn_pages = slots;
	node->rn_nslots = want;
}

/* ramfs_store, a page at a time, and the write's touch */
static void
t_write(struct ramfs_node *node, uint64_t off, uint64_t len, uint32_t seed)
{
	struct ramfs_mount *rm = node->rn_mount;

	while (len > 0) {
		uint64_t index = off / PAGE_SIZE, k = MIN(len, PAGE_SIZE - (off & PAGE_MASK));
		uint8_t *page;

		t_grow(node, index);
		if (node->rn_pages[index] == NULL) {
			void *spare = ramfs_page_alloc(true);

			if (rm->rm_flash != NULL && RAMFS_BLKS(node)[index] != 0 && k < PAGE_SIZE) {
				assert(rf_io(rm->rm_flash, RAMFS_BLKS(node)[index], spare, false) == 0);
			}
			node->rn_pages[index] = spare;
			node->rn_nalloc++;
			rm->rm_pages++;
			rm->rm_fdirty++;
			os_atomic_inc(&ramfs_pages_in_use, relaxed);
		}
		page = node->rn_pages[index];
		for (uint64_t i = 0; i < k; i++) {
			page[(off & PAGE_MASK) + i] = (uint8_t)(seed + (uint32_t)(off + i) * 2654435761u);
		}
		if (off + k > node->rn_size) {
			node->rn_size = off + k;
		}
#ifndef RAMFS_OLD
		ramfs_mark(node);
#endif
		off += k;
		len -= k;
	}
	ramfs_touch(node, true);
}

/* ramfs_resize */
static void
t_truncate(struct ramfs_node *node, uint64_t size)
{
	if (size < node->rn_size) {
		uint64_t keep = (size + PAGE_MASK) / PAGE_SIZE;

		ramfs_free_pages(node, keep);
		if ((size & PAGE_MASK) != 0 && keep - 1 < node->rn_nslots && node->rn_pages[keep - 1] != NULL) {
			bzero((char *)node->rn_pages[keep - 1] + (size & PAGE_MASK), PAGE_SIZE - (size & PAGE_MASK));
		} else if ((size & PAGE_MASK) != 0 && keep - 1 < node->rn_nslots && RAMFS_BLKS(node)[keep - 1] != 0) {
			ramfs_flash_cut(node->rn_mount, node, keep - 1, (size_t)(size & PAGE_MASK));
		}
	}
	node->rn_size = size;
	ramfs_touch(node, true);
}

/* ramfs_vnop_remove (and the reclaim of a node with no vnode) */
static void
t_unlink(struct ramfs_node *dir, struct ramfs_dirent *de)
{
	struct ramfs_node *node = de->rd_node;

	node->rn_nlink--;
	ramfs_touch(node, false);
	ramfs_dir_remove(dir, de);
	if (node->rn_nlink == 0) {
		ramfs_node_free(node);
	}
}

static void
t_rmdir(struct ramfs_node *dir, struct ramfs_dirent *de)
{
	struct ramfs_node *node = de->rd_node;

	dir->rn_nlink--;
	node->rn_nlink = 0;
	node->rn_parent = NULL;
	ramfs_dir_remove(dir, de);
	ramfs_node_free(node);
}

static void
t_link(struct ramfs_node *dir, const char *name, struct ramfs_node *node)
{
	node->rn_nlink++;
	ramfs_touch(node, false);
	ramfs_dir_add(dir, ramfs_dirent_alloc(name, strlen(name)), node);
}

/* ramfs_vnop_rename, without a victim (the test picks a free name) */
static void
t_rename(struct ramfs_node *fdir, struct ramfs_dirent *fde, struct ramfs_node *tdir, const char *name)
{
	struct ramfs_node *node = fde->rd_node;

	ramfs_dir_add(tdir, ramfs_dirent_alloc(name, strlen(name)), node);
	ramfs_dir_remove(fdir, fde);
	if (node->rn_type == VDIR && fdir != tdir) {
		fdir->rn_nlink--;
		tdir->rn_nlink++;
		node->rn_parent = tdir;
	}
	ramfs_touch(node, false);
}

static void
t_setxattr(struct ramfs_node *node, const char *name, uint32_t size, uint32_t seed)
{
	struct ramfs_xattr *xa;

	TAILQ_FOREACH(xa, &node->rn_xattrs, rx_link) {
		if (strcmp(xa->rx_name, name) == 0) {
			TAILQ_REMOVE(&node->rn_xattrs, xa, rx_link);
			node->rn_xattr_bytes -= xa->rx_namelen + xa->rx_size;
			ramfs_xattr_free(xa);
			break;
		}
	}
	xa = kalloc_type(struct ramfs_xattr, Z_WAITOK);
	xa->rx_namelen = strlen(name);
	xa->rx_name = kalloc_data(xa->rx_namelen + 1, Z_WAITOK);
	memcpy(xa->rx_name, name, xa->rx_namelen + 1);
	xa->rx_size = size;
	xa->rx_data = size ? kalloc_data(size, Z_WAITOK) : NULL;
	for (uint32_t i = 0; i < size; i++) {
		((uint8_t *)xa->rx_data)[i] = (uint8_t)(seed + i * 7);
	}
	TAILQ_INSERT_TAIL(&node->rn_xattrs, xa, rx_link);
	node->rn_xattr_bytes += xa->rx_namelen + size;
	ramfs_touch(node, false);
}

/* ---- the tree, described: every name from the root, sorted, with what a commit keeps of its node ---- */

struct buf { char *p; size_t n, cap; };

static void
bput(struct buf *b, const char *fmt, ...)
{
	va_list ap;
	int k;

	for (;;) {
		va_start(ap, fmt);
		k = vsnprintf(b->p + b->n, b->cap - b->n, fmt, ap);
		va_end(ap);
		if ((size_t)k < b->cap - b->n) {
			b->n += (size_t)k;
			return;
		}
		b->cap = b->cap ? 2 * b->cap + (size_t)k : 4096 + (size_t)k;
		b->p = realloc(b->p, b->cap);
	}
}

static uint64_t
content_sum(struct ramfs_node *node)
{
	uint64_t h = RF_SUM0;
	uint8_t page[PAGE_SIZE];

	for (uint64_t off = 0; off < node->rn_size; off += PAGE_SIZE) {
		uint64_t i = off / PAGE_SIZE, k = MIN((uint64_t)PAGE_SIZE, node->rn_size - off);

		if (i < node->rn_nslots && node->rn_pages[i] != NULL) {
			memcpy(page, node->rn_pages[i], PAGE_SIZE);
		} else if (i < node->rn_nslots && RAMFS_BLKS(node)[i] != 0) {
			ramfs_flash_fetch(node->rn_mount, RAMFS_BLKS(node)[i], off, page, PAGE_SIZE);
		} else {
			memset(page, 0, PAGE_SIZE);
		}
		h = rf_sum(h, page, (size_t)k);
	}
	return h;
}

static int
de_cmp(const void *a, const void *b)
{
	const struct ramfs_dirent *x = *(struct ramfs_dirent *const *)a, *y = *(struct ramfs_dirent *const *)b;

	return strcmp(x->rd_name, y->rd_name);
}

static void
describe(struct buf *b, struct ramfs_node *dir, const char *path)
{
	struct ramfs_dirent *de, **list;
	size_t n = 0, i = 0;

	TAILQ_FOREACH(de, &dir->rn_entries, rd_link) {
		n++;
	}
	list = calloc(n + 1, sizeof(*list));
	TAILQ_FOREACH(de, &dir->rn_entries, rd_link) {
		list[i++] = de;
	}
	qsort(list, n, sizeof(*list), de_cmp);
	for (i = 0; i < n; i++) {
		struct ramfs_node *node = list[i]->rd_node;
		struct ramfs_xattr *xa;
		uint64_t xs = RF_SUM0;
		char sub[4096];

		snprintf(sub, sizeof(sub), "%s/%s", path, list[i]->rd_name);
		TAILQ_FOREACH(xa, &node->rn_xattrs, rx_link) {
			xs = rf_sum(xs, xa->rx_name, xa->rx_namelen);
			xs = rf_sum(xs, xa->rx_data, xa->rx_size);
		}
		bput(b, "%s t%d i%llu m%o n%u s%llu mt%ld.%ld ct%ld.%ld k%llu x%llx", sub, (int)node->rn_type,
		    (unsigned long long)node->rn_ino, node->rn_mode, node->rn_type == VDIR ? node->rn_nlink : node->rn_nlink,
		    (unsigned long long)node->rn_size, (long)node->rn_mtime.tv_sec, node->rn_mtime.tv_nsec,
		    (long)node->rn_ctime.tv_sec, node->rn_ctime.tv_nsec, (unsigned long long)node->rn_cookies,
		    (unsigned long long)xs);
		if (node->rn_type == VREG) {
			bput(b, " c%llx", (unsigned long long)content_sum(node));
		} else if (node->rn_type == VLNK) {
			bput(b, " -> %s", node->rn_target);
		}
		bput(b, "\n");
		if (node->rn_type == VDIR) {
			describe(b, node, sub);
		}
	}
	free(list);
}

static char *
snapshot(struct ramfs_mount *rm)
{
	struct buf b = { 0 };

	bput(&b, "/ m%o n%u k%llu next%llu\n", rm->rm_root->rn_mode, rm->rm_root->rn_nlink,
	    (unsigned long long)rm->rm_root->rn_cookies, (unsigned long long)rm->rm_next_ino);
	describe(&b, rm->rm_root, "");
	return b.p;
}

/* ---- random changes ---- */

static uint64_t rng = 88172645463325252ull;
static uint64_t
rnd(uint64_t n)
{
	rng ^= rng << 13;
	rng ^= rng >> 7;
	rng ^= rng << 17;
	return n ? rng % n : 0;
}

/* a random node of the tree (a walk down from the root), and the entry naming it */
static struct ramfs_node *
pick(struct ramfs_mount *rm, struct ramfs_node **parent, struct ramfs_dirent **entry, bool dirs_only)
{
	struct ramfs_node *dir = rm->rm_root;

	*parent = NULL;
	*entry = NULL;
	for (int depth = 0; depth < 6; depth++) {
		struct ramfs_dirent *de;
		uint64_t k = 0, n = dir->rn_nentries;

		if (n == 0 || rnd(4) == 0) {
			break;
		}
		k = rnd(n);
		TAILQ_FOREACH(de, &dir->rn_entries, rd_link) {
			if (k-- == 0) {
				break;
			}
		}
		if (dirs_only && de->rd_node->rn_type != VDIR) {
			break;
		}
		*parent = dir;
		*entry = de;
		if (de->rd_node->rn_type != VDIR) {
			return de->rd_node;
		}
		dir = de->rd_node;
	}
	return *entry ? (*entry)->rd_node : rm->rm_root;
}

static bool
inside(struct ramfs_node *node, struct ramfs_node *dir)    /* dir is node or below it */
{
	for (; dir != NULL; dir = dir->rn_parent == dir ? NULL : dir->rn_parent) {
		if (dir == node) {
			return true;
		}
	}
	return false;
}

static unsigned names;

static void
one_change(struct ramfs_mount *rm)
{
	struct ramfs_node *parent, *node, *dir;
	struct ramfs_dirent *de, *dde;
	char name[32];

	snprintf(name, sizeof(name), "n%u", names++);
	switch (rnd(12)) {
	case 0: case 1:
		dir = pick(rm, &parent, &de, true);
		(void)t_create(rm, dir->rn_type == VDIR ? dir : rm->rm_root, name, VREG, NULL);
		break;
	case 2:
		dir = pick(rm, &parent, &de, true);
		(void)t_create(rm, dir->rn_type == VDIR ? dir : rm->rm_root, name, rnd(3) ? VDIR : VLNK, "../somewhere/else");
		break;
	case 3: case 4: case 5:
		node = pick(rm, &parent, &de, false);
		if (node->rn_type == VREG) {
			uint64_t off = rnd(4) == 0 ? node->rn_size : rnd(6 * PAGE_SIZE);

			t_write(node, off, 1 + rnd(rnd(3) ? 3000 : 3 * PAGE_SIZE), (uint32_t)rnd(1u << 30));
		}
		break;
	case 6:
		node = pick(rm, &parent, &de, false);
		if (node->rn_type == VREG) {
			t_truncate(node, rnd(node->rn_size + 1));
		}
		break;
	case 7:
		node = pick(rm, &parent, &de, false);
		if (de != NULL && node->rn_type != VDIR) {
			t_unlink(parent, de);
		} else if (de != NULL && node->rn_type == VDIR && node->rn_nentries == 0) {
			t_rmdir(parent, de);
		}
		break;
	case 8: {
		struct ramfs_node *tparent;

		node = pick(rm, &parent, &de, false);
		dir = pick(rm, &tparent, &dde, true);
		if (de != NULL && dir->rn_type == VDIR && !(node->rn_type == VDIR && inside(node, dir))) {
			t_rename(parent, de, dir, name);
		}
		break;
	}
	case 9:
		node = pick(rm, &parent, &de, false);
		dir = pick(rm, &parent, &dde, true);
		if (node->rn_type == VREG && dir->rn_type == VDIR) {
			t_link(dir, name, node);
		}
		break;
	case 10:
		node = pick(rm, &parent, &de, false);
		snprintf(name, sizeof(name), "com.test.%u", (unsigned)rnd(4));
		t_setxattr(node, name, (uint32_t)rnd(rnd(8) ? 64 : 40000), (uint32_t)rnd(1000));
		break;
	default:
		node = pick(rm, &parent, &de, false);
		node->rn_mode = (uint32_t)rnd(0777);
		ramfs_touch(node, false);
		break;
	}
}

static const char *
some_why(void)
{
	static const char *const whys[] = { "timer", "timer", "timer", "sync", "sync", "dirty pages", "sysctl" };

	return whys[rnd(sizeof(whys) / sizeof(whys[0]))];
}

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { quiet = false; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); failures++; } } while (0)

static void
fresh_device(void)
{
	free(dev);
	dev = calloc(DEV_BLOCKS, PAGE_SIZE);
}

/* ---- scenarios ---- */

/* rounds of changes and commits; after each, power lost at a random write, the device mounted as it was there */
static void
scenario_random(unsigned rounds, unsigned changes)
{
	int error;
	struct ramfs_mount *rm;
	uint64_t deltas = 0, fulls = 0;

	fresh_device();
	rm = t_mount(&error);
	CHECK(rm != NULL, "a new store mounts (%d)", error);
	CHECK(ramfs_flash_commit(rm, "timer") == 0, "the first commit");
	for (unsigned round = 0; round < rounds && failures == 0; round++) {
		uint8_t *start = malloc((size_t)DEV_BLOCKS * PAGE_SIZE);
		char *start_tree = snapshot(rm), **trees = NULL;
		size_t *at = NULL, ncommits = 0, cut;
		struct ramfs_mount *again;
		const char *want;
		char *got;

		memcpy(start, dev, (size_t)DEV_BLOCKS * PAGE_SIZE);
		nwlog = 0;
		logging = true;
		for (unsigned c = 0; c < changes; c++) {
			one_change(rm);
			if (rnd(8) == 0) {
				uint64_t g = rm->rm_flash->gen;
				const char *why = some_why();

				CHECK(ramfs_flash_commit(rm, why) == 0, "commit (%s)", why);
				if (rm->rm_flash->gen != g) {
					trees = realloc(trees, (ncommits + 1) * sizeof(*trees));
					at = realloc(at, (ncommits + 1) * sizeof(*at));
					trees[ncommits] = snapshot(rm);
					at[ncommits] = nwlog;
					ncommits++;
#ifndef RAMFS_OLD
					if (rm->rm_flash->ndeltas == 0) {
						fulls++;
					} else {
						deltas++;
					}
#else
					fulls++;
#endif
				}
			}
		}
		logging = false;

		/* power lost after `cut` of the round's writes: the newest commit whose writes all went down is the tree */
		cut = rnd(nwlog + 1);
		want = start_tree;
		for (size_t i = 0; i < ncommits; i++) {
			if (at[i] <= cut) {
				want = trees[i];
			}
		}
		memcpy(dev, start, (size_t)DEV_BLOCKS * PAGE_SIZE);
		for (size_t i = 0; i < cut; i++) {
			memcpy(dev + wlog[i].off, wlog[i].data, wlog[i].len);
		}
		again = t_mount(&error);
		CHECK(again != NULL, "round %u: the device as at write %zu of %zu mounts (%d)", round, cut, nwlog, error);
		if (again == NULL) {
			break;
		}
		got = snapshot(again);
		CHECK(strcmp(got, want) == 0, "round %u: power lost at write %zu of %zu (%zu commits): the tree read back is "
		    "not the last commit down\n--- want\n%.3000s\n--- got\n%.3000s", round, cut, nwlog, ncommits, want, got);
		free(got);
		for (size_t i = 0; i < nwlog; i++) {
			free(wlog[i].data);
		}
		for (size_t i = 0; i < ncommits; i++) {
			free(trees[i]);
		}
		free(trees);
		free(at);
		free(start_tree);
		free(start);
		rm = again;                     /* (the old mount is let go of: power was lost) */
	}
	quiet = false;
	printf("random: %u rounds of %u changes: %llu full commits and %llu deltas, every cut read back as the last commit down\n",
	    rounds, changes, (unsigned long long)fulls, (unsigned long long)deltas);
	quiet = true;
}

/* more deltas than RF_MAX_DELTAS: a full commit comes by itself; a mount reads the store back at every step */
static void
scenario_chain(void)
{
#ifndef RAMFS_OLD
	int error;
	struct ramfs_mount *rm;
	uint32_t most = 0;
	uint64_t full_seen = 0;

	fresh_device();
	rm = t_mount(&error);
	/*
	 * a tree as large as the phone's, in proportion: its full stream many times what RF_MAX_DELTAS small deltas take
	 * (the other limit, deltas past half the full stream, is reached first by a small tree)
	 */
	for (unsigned d = 0; d < 20; d++) {
		char name[64];
		struct ramfs_node *dir;

		snprintf(name, sizeof(name), "big%u", d);
		dir = t_create(rm, rm->rm_root, name, VDIR, NULL);
		for (unsigned i = 0; i < 2500; i++) {
			snprintf(name, sizeof(name), "com.example.some-application.file-%u.plist", i);
			(void)t_create(rm, dir, name, VREG, NULL);
		}
	}
	CHECK(ramfs_flash_commit(rm, "timer") == 0, "the first commit");
	CHECK(rm->rm_flash->full.count > 4 * RF_MAX_DELTAS, "a full stream of %llu blocks",
	    (unsigned long long)rm->rm_flash->full.count);
	(void)t_create(rm, rm->rm_root, "small", VREG, NULL);
	for (unsigned i = 0; i < RF_MAX_DELTAS * 2 + 10 && failures == 0; i++) {
		struct ramfs_mount *again;
		struct ramfs_dirent *de;
		char *a, *b;

		/* (a small file written: a delta of a block or so, as most of the phone's are) */
		TAILQ_FOREACH(de, &rm->rm_root->rn_entries, rd_link) {
			if (strcmp(de->rd_name, "small") == 0) {
				t_write(de->rd_node, rnd(3 * PAGE_SIZE), 1 + rnd(5000), (uint32_t)i);
			}
		}
		CHECK(ramfs_flash_commit(rm, "timer") == 0, "commit %u", i);
		most = MAX(most, rm->rm_flash->ndeltas);
		full_seen += rm->rm_flash->ndeltas == 0;
		CHECK(rm->rm_flash->ndeltas <= RF_MAX_DELTAS, "%u deltas", rm->rm_flash->ndeltas);
		if (i % 37 == 0 || rm->rm_flash->ndeltas == RF_MAX_DELTAS) {
			a = snapshot(rm);
			again = t_mount(&error);
			CHECK(again != NULL, "mount after commit %u (%d)", i, error);
			b = again ? snapshot(again) : strdup("");
			CHECK(strcmp(a, b) == 0, "after commit %u (%u deltas) the store reads back otherwise", i, rm->rm_flash->ndeltas);
			CHECK(again == NULL || again->rm_flash->ndeltas == rm->rm_flash->ndeltas, "the chain's length read back");
			free(a);
			free(b);
			rm = again;
		}
	}
	CHECK(most == RF_MAX_DELTAS && full_seen >= 2, "the chain reached %u deltas, %llu full commits", most,
	    (unsigned long long)full_seen);
	quiet = false;
	printf("chain: up to %u deltas, then a full commit by itself (%llu); the store read back along the way\n", most,
	    (unsigned long long)full_seen);
	quiet = true;
#endif
}

/* a random tree, unmounted (a full commit), the device and its description to files */
static void
scenario_save(const char *path)
{
	int error;
	struct ramfs_mount *rm;
	char name[4096];
	char *tree;
	FILE *fp;

	fresh_device();
	rm = t_mount(&error);
	CHECK(rm != NULL, "a new store");
	for (unsigned i = 0; i < 3000; i++) {
		one_change(rm);
		if (rnd(10) == 0) {
			CHECK(ramfs_flash_commit(rm, some_why()) == 0, "commit");
		}
	}
	tree = snapshot(rm);
	ramfs_flash_close(rm);                  /* (unmount: a last commit, a full one) */
	snprintf(name, sizeof(name), "%s.img", path);
	fp = fopen(name, "wb");
	fwrite(dev, PAGE_SIZE, DEV_BLOCKS, fp);
	fclose(fp);
	snprintf(name, sizeof(name), "%s.tree", path);
	fp = fopen(name, "wb");
	fputs(tree, fp);
	fclose(fp);
	quiet = false;
	printf("save: %s.img and %s.tree\n", path, path);
	quiet = true;
}

static void
scenario_load(const char *path)
{
	int error;
	struct ramfs_mount *rm;
	char name[4096], *want, *got;
	size_t n;
	FILE *fp;

	fresh_device();
	snprintf(name, sizeof(name), "%s.img", path);
	fp = fopen(name, "rb");
	CHECK(fp != NULL && fread(dev, PAGE_SIZE, DEV_BLOCKS, fp) == DEV_BLOCKS, "read %s", name);
	if (fp) {
		fclose(fp);
	}
	snprintf(name, sizeof(name), "%s.tree", path);
	fp = fopen(name, "rb");
	want = calloc(1, 64u << 20);
	n = fp ? fread(want, 1, (64u << 20) - 1, fp) : 0;
	if (fp) {
		fclose(fp);
	}
	CHECK(n > 0, "read %s", name);
	rm = t_mount(&error);
	CHECK(rm != NULL, "the saved store mounts (%d)", error);
	got = rm ? snapshot(rm) : strdup("");
	CHECK(strcmp(got, want) == 0, "the saved store reads back otherwise\n--- want\n%.2000s\n--- got\n%.2000s", want, got);
	quiet = false;
	printf("load: %s read back whole (%zu bytes of description)\n", path, n);
	quiet = true;
}

int
main(int argc, char **argv)
{
	if (argc < 2) {
		puts("random chain");
		return 0;
	}
	if (argc > 3) {
		rng ^= strtoull(argv[3], NULL, 0) * 0x9e3779b97f4a7c15ull;
	}
	if (strcmp(argv[1], "random") == 0) {
		scenario_random(25, 300);
	} else if (strcmp(argv[1], "chain") == 0) {
		scenario_chain();
	} else if (strcmp(argv[1], "save") == 0 && argc > 2) {
		scenario_save(argv[2]);
	} else if (strcmp(argv[1], "load") == 0 && argc > 2) {
		scenario_load(argv[2]);
	} else {
		fprintf(stderr, "ramfs_flash_test: no scenario %s\n", argv[1]);
		return 2;
	}
	if (failures) {
		fprintf(stderr, "ramfs_flash_test %s: %d failures\n", argv[1], failures);
		return 1;
	}
	return 0;
}
