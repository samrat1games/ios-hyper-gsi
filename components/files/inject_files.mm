/*
 * libhakios-files.dylib: Files ("On My iPhone") never crashes on a missing boot volume node, and says why it is missing.
 *
 * What crashed (iOS 27.0 24A437, boot-r6-0405.log, 9 launches in a row): Files reopens its last location, On My
 * iPhone; DOCHierarchyController resolvedLocation -> DOCRootNode.rootNode(for:) -> +[FILocalStorageNode
 * sharedNodeWithDomain:] -> +[FINode fiNodeFromURL:] -> +[FINode fileSystemNodeFromURL:options:] -> TNode::
 * GetNodeFromURL -> TNode::GetNodeFromPath, signal 11 at far 0x10. From the disassembly (DesktopServicesPriv):
 * GetNodeFromPath starts its walk at TGlobalNodes::BootNode() (0x20fd9f218) and, on the first component, reads
 * the node's info through it without a check (0x20fd9f3c4..3dc: TNodeFromFINode(nil) = 0, ldp x25, x23,
 * [x23, #0x10]). Every later step checks the child it finds (0x20fd9f584); only the first node is taken on trust.
 * BootNode() is made once (dispatch_once, ____ZN12TGlobalNodes8BootNodeEv_block_invoke): TCFURLInfo::BootURL()
 * (CFURLCreateFileReferenceURL of "/") -> TFSVolumeInfo::AddVolume -> TCFURLInfo::GetVolumeID (the volume
 * identifier; none = error -35) -> TFSVolumeInfo::InitializeFileSystemVolume (TFSInfo::initialize,
 * _CFURLGetVolumePropertyFlags, GetVolumeInfoRecord); any error there and the node is left nil for good.
 * So the boot volume ("/", our APFS driver's read-only system volume) is not taken by DesktopServices here; which
 * of those steps refuses it is not readable offline: the first run with this library says it (below).
 *
 * What this does, in every program it is put in (etc/inject.conf: Files, the document picker's service):
 *   - +[FINode fileSystemNodeFromURL:options:] (the call every Objective-C lookup of a file URL goes through, and the
 *     one that crashed) first asks TGlobalNodes::BootNode() -- what GetNodeFromPath itself asks first, on the same
 *     thread, so nothing new is run. A node there: Apple's method, as it is. None: nil, Apple's own "not found"
 *     (its callers take it: DOCRootNode.rootNode(for:) returns FINode?, sharedNodeWithDomain: has its own nil path),
 *     said once, with the diagnosis below.
 *   - BootNode() is not exported: it is found at its place in this build's DesktopServicesPriv (header + 0x3f80)
 *     and its first eight instructions are compared with the ones read there; anything else and the method is left
 *     alone ("guard OFF"), which is the behaviour without this library.
 *   - The diagnosis, once per process, the first time the node is missing: the same questions BootNode's making asks
 *     of "/", with the same arguments, in its order, one "step" line each ("ok" or "FAIL" and the error), then one
 *     "verdict" line naming the first step that fails (r8-apfs, from DesktopServicesPriv 24A437's code):
 *       1 TCFURLInfo::BootURL()            CFURLCreateFileReferenceURL of "/"
 *       2 TCFURLInfo::GetVolumeID()        kCFURLVolumeIdentifierKey (none: -35)
 *       3 TFSInfo::initialize()            _CFURLCopyResourcePropertyValuesAndFlags(url, 3, .., mask 0x1ffff) as
 *                                          TFSInfo::FetchProperties calls it (0x20fd771a0: fails only with an error),
 *                                          then: neither directory, file nor link = -43; a volume that is a device
 *                                          file system (VolumeIsAll 0x10000) = -43
 *       4 InitializeFileSystemVolume       _CFURLGetVolumePropertyFlags, mask 0x2323ca00000002cf (0x20fd767d4)
 *       5 TCFURLInfo::GetVolumeInfoRecord  its two getattrlist (not fatal: they only clear bits), property flags mask
 *                                          0x250b885000000001, kCFURLVolumeAvailableCapacityKey (fails only with an
 *                                          error; nil or 0 are taken), and Apple's own function called as it is
 *                                          (read only; header + 0x8778, its first ten instructions compared first)
 *       6 TNode::CreateNode                nil for a mount trigger (resource flag 0x10000)
 *     plus "info" lines that are not BootNode's questions (statfs numbers, getattrlist with ATTR_CMN_RETURNED_ATTRS:
 *     which attributes the kernel returns for "/"). Only system paths are printed, no file names.
 * It never writes a file, and never touches Files' saved state: the owner's files and Files' choices stay as they are.
 */
#import <Foundation/Foundation.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/mount.h>
#include <unistd.h>

/* 24A437's DesktopServicesPriv: its Mach-O header at 0x20fd71000, TGlobalNodes::BootNode() at 0x20fd74f80 */
#define BOOTNODE_OFFSET 0x3f80u
static const uint32_t bootnode_code[8] = {
	0xd503237f,     /* pacibsp */
	0xd10243ff,     /* sub sp, sp, #0x90 */
	0xa9074ff4,     /* stp x20, x19, [sp, #0x70] */
	0xa9087bfd,     /* stp fp, lr, [sp, #0x80] */
	0x910203fd,     /* add fp, sp, #0x80 */
	0xaa0803f3,     /* mov x19, x8 (the TNodePtr it returns, through x8) */
	0xb0326108,     /* adrp x8, (TGlobalNodes::GlobalNodes' once) */
	0xf9443d08,     /* ldr x8, [x8, #0x878] */
};

/*
 * 24A437's TCFURLInfo::GetVolumeInfoRecord(const __CFURL *, VolumeInfoRecord &) at 0x20fd79778: static, the URL in x0,
 * the record in x1, an OSStatus back. Read only (getattrlist, CFURL properties, statfs). Called by the diagnosis only.
 */
#define VOLINFO_OFFSET 0x8778u
static const uint32_t volinfo_code[10] = {
	0xd503237f,     /* pacibsp */
	0xa9bb6ffc,     /* stp x28, x27, [sp, #-0x50]! */
	0xa9015ff8,     /* stp x24, x23, [sp, #0x10] */
	0xa90257f6,     /* stp x22, x21, [sp, #0x20] */
	0xa9034ff4,     /* stp x20, x19, [sp, #0x30] */
	0xa9047bfd,     /* stp fp, lr, [sp, #0x40] */
	0x910103fd,     /* add fp, sp, #0x40 */
	0xd122c3ff,     /* sub sp, sp, #0x8b0 */
	0xaa0103f3,     /* mov x19, x1 (the record) */
	0xaa0003f4,     /* mov x20, x0 (the URL) */
};

/* What it fills (from its code): flags at 0, the rounding unit at 8 (4096), the available capacity at 0x10,
 * the volume type name at 0x18 (a strong NSString, released by it first: must start nil). Spare room after. */
struct HKVolumeInfoRecord {
	uint32_t flags;
	uint32_t pad;
	uint64_t unit;
	uint64_t capacity;
	void *type_name;
	uint64_t spare[8];
};
typedef int (*volume_info_record_fn)(CFURLRef, struct HKVolumeInfoRecord *);
static volume_info_record_fn volume_info_record;

/*
 * What BootNode() returns: a TNodePtr, one strong FINode pointer with a destructor -- a class returned through x8,
 * as the C++ ABI has it for a type that is not trivial to return. This one has a destructor for that reason alone,
 * and gives the reference it holds back there.
 */
struct HKNodePtr {
	void *node;
	HKNodePtr() : node(NULL) {}
	~HKNodePtr()
	{
		if (node != NULL) {
			CFRelease((CFTypeRef)node);
		}
	}
};
typedef HKNodePtr (*boot_node_fn)(void);

static boot_node_fn boot_node;
static volatile int boot_state;         /* 0 not asked yet, 1 there, 2 missing (BootNode() is made once: it stays so) */
static volatile int diagnosed;
static IMP old_fs_node;
static volatile int hooked;

static void
say(const char *format, ...)
{
	char line[400];
	va_list ap;
	int n, fd;

	n = snprintf(line, sizeof(line), "hakios-files: %s[%d]: ", getprogname(), getpid());
	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) {
		n = (int)sizeof(line) - 2;
	}
	line[n++] = '\n';
	fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		write(fd, line, (size_t)n);
		close(fd);
	}
}

/* "domain code" of a CFError, for one line */
static void
error_text(CFErrorRef error, char *buf, size_t size)
{
	char domain[96] = "?";

	if (error == NULL) {
		snprintf(buf, size, "(no error given)");
		return;
	}
	CFStringGetCString(CFErrorGetDomain(error), domain, sizeof(domain), kCFStringEncodingUTF8);
	snprintf(buf, size, "%s %ld", domain, (long)CFErrorGetCode(error));
}

static void
url_text(CFTypeRef value, char *buf, size_t size)
{
	buf[0] = 0;
	if (value == NULL) {
		snprintf(buf, size, "(none)");
	} else if (CFGetTypeID(value) == CFURLGetTypeID()) {
		CFStringGetCString(CFURLGetString((CFURLRef)value), buf, (CFIndex)size, kCFStringEncodingUTF8);
	} else if (CFGetTypeID(value) == CFStringGetTypeID()) {
		CFStringGetCString((CFStringRef)value, buf, (CFIndex)size, kCFStringEncodingUTF8);
	} else {
		CFStringRef d = CFCopyDescription(value);

		if (d != NULL) {
			CFStringGetCString(d, buf, (CFIndex)size, kCFStringEncodingUTF8);
			CFRelease(d);
		}
	}
}

static void
statfs_line(const char *path)
{
	struct statfs sf;

	if (statfs(path, &sf) != 0) {
		say("  statfs %s: errno %d", path, errno);
		return;
	}
	say("  statfs %s: %s from %s on %s, fsid 0x%x:0x%x, flags 0x%x", path, sf.f_fstypename, sf.f_mntfromname,
	    sf.f_mntonname, (unsigned)sf.f_fsid.val[0], (unsigned)sf.f_fsid.val[1], (unsigned)sf.f_flags);
	say("  info statfs %s: bsize %u, blocks %llu, bfree %llu, bavail %llu, files %llu, ffree %llu", path,
	    (unsigned)sf.f_bsize, (unsigned long long)sf.f_blocks, (unsigned long long)sf.f_bfree,
	    (unsigned long long)sf.f_bavail, (unsigned long long)sf.f_files, (unsigned long long)sf.f_ffree);
}

/*
 * getattrlist(2) of "/" exactly as TCFURLInfo::GetVolumeInfoRecord asks it (bitmapcount 5, these volume attributes
 * alone, these options, this buffer size): 0 or the errno.
 */
static int
volattr_exact(attrgroup_t vol, unsigned int options, size_t size)
{
	struct attrlist al;
	uint64_t buf[16];

	memset(&al, 0, sizeof(al));
	memset(buf, 0, sizeof(buf));
	al.bitmapcount = ATTR_BIT_MAP_COUNT;
	al.volattr = vol;
	return getattrlist("/", &al, buf, size, options) == 0 ? 0 : errno;
}

/*
 * Not a question of BootNode's: getattrlist of "/" with ATTR_CMN_RETURNED_ATTRS (so nothing the filesystem leaves
 * out fails the call), saying which of the asked attributes the kernel returned and which it left out.
 */
static void
returned_line(const char *what, attrgroup_t common, attrgroup_t vol, unsigned int options)
{
	struct attrlist al;
	uint64_t buf[256];
	attribute_set_t got;

	memset(&al, 0, sizeof(al));
	memset(buf, 0, sizeof(buf));
	al.bitmapcount = ATTR_BIT_MAP_COUNT;
	al.commonattr = ATTR_CMN_RETURNED_ATTRS | common;
	al.volattr = vol;
	if (getattrlist("/", &al, buf, sizeof(buf), options) != 0) {
		say("  info getattrlist / %s: errno %d", what, errno);
		return;
	}
	memcpy(&got, (const char *)buf + sizeof(uint32_t), sizeof(got));
	say("  info getattrlist / %s: returned common 0x%x vol 0x%x, left out common 0x%x vol 0x%x", what,
	    (unsigned)got.commonattr, (unsigned)got.volattr, (unsigned)(common & ~got.commonattr),
	    (unsigned)(vol & ~got.volattr & ~ATTR_VOL_INFO));
}

/* the first step that fails (the verdict line) */
static char first_fail[96];

static void
step(int n, const char *name, int ok, const char *format, ...)
{
	char text[260];
	va_list ap;

	va_start(ap, format);
	vsnprintf(text, sizeof(text), format, ap);
	va_end(ap);
	say("  step %d %s: %s%s%s", n, name, ok ? "ok" : "FAIL", text[0] != 0 ? " " : "", text);
	if (!ok && first_fail[0] == 0) {
		snprintf(first_fail, sizeof(first_fail), "step %d %s", n, name);
	}
}

static void
release_error(CFErrorRef *error)
{
	if (*error != NULL) {
		CFRelease(*error);
		*error = NULL;
	}
}

/* a name as said in the log: Apple's two spellings of iCloud Drive as they are, anything else only by its length */
static void
name_text(id value, char *buf, size_t size)
{
	if (value == nil || ![value isKindOfClass:[NSString class]]) {
		snprintf(buf, size, "(none)");
	} else if ([value isEqualToString:@"iCloud Drive"] || [value isEqualToString:@"iCloudDrive"] ||
	    [value isEqualToString:[NSString stringWithFormat:@"iCloud%CDrive", (unichar)0xa0]]) {
		snprintf(buf, size, "\"%s\"", [value UTF8String]);
	} else {
		snprintf(buf, size, "(%lu characters)", (unsigned long)[value length]);
	}
}

/*
 * Where Files' "iCloudDrive" comes from (not BootNode's): the main iCloud Drive domain as FileProvider gives it to Files
 * (+[FPProviderDomain fetchProviderDomainWithID:completionHandler:], answered later, from fileproviderd or its domain
 * cache), and the provider's names in LaunchServices (FPDProviderDescriptor initWithExtensionRecord: takes
 * infoDictionary's CFBundleDisplayName for com.apple. providers).
 */
static void
icloud_names(void)
{
	Class domain_class = NSClassFromString(@"FPProviderDomain");
	Class record_class = NSClassFromString(@"LSApplicationExtensionRecord");
	char a[64], b[64];

	if (record_class != Nil) {
		id r = [[record_class alloc] performSelector:@selector(initWithBundleIdentifier:error:)
		    withObject:@"com.apple.CloudDocs.iCloudDriveFileProvider" withObject:nil];
		id info = r != nil ? [r valueForKey:@"infoDictionary"] : nil;
		id plain = info != nil && [info respondsToSelector:@selector(objectForKey:ofClass:)] ?
		    [info performSelector:@selector(objectForKey:ofClass:) withObject:@"CFBundleDisplayName"
		    withObject:[NSString class]] : nil;

		name_text(r != nil ? [r valueForKey:@"localizedName"] : nil, a, sizeof(a));
		name_text(plain, b, sizeof(b));
		say("  info iCloud Drive's provider in LaunchServices: localized name %s, Info.plist CFBundleDisplayName %s", a, b);
		[r release];
	}
	if (domain_class != Nil && [domain_class respondsToSelector:@selector(mainICloudDriveDomainID)] &&
	    [domain_class respondsToSelector:@selector(fetchProviderDomainWithID:completionHandler:)]) {
		id identifier = [domain_class performSelector:@selector(mainICloudDriveDomainID)];
		/* (r9) none here: fetchProviderDomainWithID: asserts on nil (NSInternalInconsistencyException "providerDomainID",
		   Files' SIGABRT on On My iPhone, boot-r9-tests1.log 7138-7172) */
		if (identifier == nil) {
			say("  info iCloud Drive's domain: FPProviderDomain mainICloudDriveDomainID is none: not asked");
			return;
		}
		void (^answer)(id, NSError *) = ^(id d, NSError *error) {
			char x[64], y[64], z[64];

			if (d == nil) {
				say("  info iCloud Drive's domain as FileProvider gives it: none (%s)",
				    error != nil ? error.domain.UTF8String : "no error given");
				return;
			}
			name_text([d valueForKey:@"providerDisplayName"], x, sizeof(x));
			name_text([d valueForKey:@"domainDisplayName"], y, sizeof(y));
			name_text([d valueForKey:@"domainFullDisplayName"], z, sizeof(z));
			say("  info iCloud Drive's domain as FileProvider gives it: provider %s, domain %s, full %s", x, y, z);
		};

		@try {
			[domain_class performSelector:@selector(fetchProviderDomainWithID:completionHandler:) withObject:identifier
			    withObject:[[answer copy] autorelease]];
		} @catch (NSException *e) {
			say("  info iCloud Drive's domain: FileProvider refused the question (%s)", e.name.UTF8String);
		}
	}
}

/*
 * The questions TGlobalNodes::BootNode()'s making asks of "/", in its order and with its arguments (DesktopServicesPriv
 * 24A437: ____ZN12TGlobalNodes8BootNodeEv_block_invoke -> TFSVolumeInfo::AddVolume -> InitializeFileSystemVolume ->
 * TFSInfo::initialize / _CFURLGetVolumePropertyFlags / TCFURLInfo::GetVolumeInfoRecord; then TNode::CreateNode).
 * Every error DesktopServices takes as fatal there is one it gets back as a CFError (TCFURLInfo::TranslateCFError of
 * none is 0): a call that says no without an error is "ok" here as it is there.
 */
static void
diagnose(void)
{
	typedef Boolean (*volume_flags_fn)(CFURLRef, uint64_t, uint64_t *, CFErrorRef *);
	typedef Boolean (*values_flags_fn)(CFURLRef, uint64_t, uint64_t *, void *, uint64_t, uint64_t *, CFErrorRef *);
	volume_flags_fn volume_flags = (volume_flags_fn)dlsym(RTLD_DEFAULT, "_CFURLGetVolumePropertyFlags");
	values_flags_fn values_flags = (values_flags_fn)dlsym(RTLD_DEFAULT, "_CFURLCopyResourcePropertyValuesAndFlags");
	CFURLRef root, ref, url;
	CFErrorRef error = NULL;
	CFTypeRef value = NULL;
	char a[300], b[160];
	int e;

	if (__sync_lock_test_and_set(&diagnosed, 1)) {
		return;
	}
	statfs_line("/");
	statfs_line("/private/var");
	root = CFURLCreateWithFileSystemPath(kCFAllocatorDefault, CFSTR("/"), kCFURLPOSIXPathStyle, true);
	if (root == NULL) {
		say("  no URL for /");
		return;
	}
	/* 1 TCFURLInfo::BootURL(): the file reference URL of "/" (its log: "Failed to get root URL") */
	ref = CFURLCreateFileReferenceURL(kCFAllocatorDefault, root, &error);
	if (ref != NULL) {
		url_text(ref, a, sizeof(a));
		step(1, "BootURL (file reference URL of /)", 1, "%s", a);
	} else {
		error_text(error, b, sizeof(b));
		step(1, "BootURL (file reference URL of /)", 0, "(%s)", b);
	}
	release_error(&error);
	url = ref != NULL ? ref : root;
	/* 2 TCFURLInfo::GetVolumeID(): kCFURLVolumeIdentifierKey, error not asked; none = -35 in InitializeFileSystemVolume */
	if (CFURLCopyResourcePropertyForKey(url, kCFURLVolumeIdentifierKey, &value, &error) && value != NULL) {
		step(2, "GetVolumeID (volume identifier)", 1, "");
	} else {
		error_text(error, b, sizeof(b));
		step(2, "GetVolumeID (volume identifier)", 0, "-35 (none: %s)", b);
	}
	if (value != NULL) {
		CFRelease(value);
		value = NULL;
	}
	release_error(&error);
	/*
	 * 3 TFSInfo::initialize -> TFSInfo::FetchProperties (0x20fd771a0): _CFURLCopyResourcePropertyValuesAndFlags(url,
	 * 3 (name + one 32-bit value), &returned, values (0x80 bytes there), mask 0x1ffff, &flags, &error). Then
	 * initialize's own check (0x20fd77020..68): neither directory (flag 2), regular file (1) nor link (4) = -43;
	 * FetchProperties (0x20fd77dbc): a volume (flag 8) that VolumeIsAll(0x10000) says is a device file system = -43.
	 */
	if (values_flags != NULL) {
		uint64_t values[64], returned = 0, flags = 0;
		Boolean said;

		memset(values, 0, sizeof(values));
		said = values_flags(url, 3, &returned, values, 0x1ffffULL, &flags, &error);
		if (said || error == NULL) {
			if ((flags & 7) == 0) {
				step(3, "TFSInfo::initialize (resource values and flags)", 0,
				    "-43: flags 0x%llx (call said %s): neither directory, file nor link", (unsigned long long)flags,
				    said ? "yes" : "no, without an error");
			} else {
				uint64_t dev = 0;
				CFErrorRef dev_error = NULL;

				if ((flags & 8) != 0 && volume_flags != NULL && volume_flags(url, 0x10000ULL, &dev, &dev_error) &&
				    dev == 0x10000ULL) {
					step(3, "TFSInfo::initialize (resource values and flags)", 0,
					    "-43: flags 0x%llx: a device file system volume", (unsigned long long)flags);
				} else {
					step(3, "TFSInfo::initialize (resource values and flags)", 1, "flags 0x%llx, returned 0x%llx",
					    (unsigned long long)flags, (unsigned long long)returned);
				}
				release_error(&dev_error);
			}
			/* 6 TNode::CreateNode (0x20fd73fe4): a mount trigger (TFSInfo bit 15 = resource flag 0x10000) is declined */
			if ((flags & 0x10000ULL) != 0) {
				step(6, "TNode::CreateNode", 0, "nil: / is a mount trigger (flags 0x%llx)", (unsigned long long)flags);
			}
		} else {
			error_text(error, b, sizeof(b));
			step(3, "TFSInfo::initialize (resource values and flags)", 0, "(%s)", b);
		}
		if ((returned & 1) != 0 && values[0] != 0) {
			CFRelease((CFTypeRef)(uintptr_t)values[0]);     /* the name, retained for the caller */
		}
		release_error(&error);
		/* the same question on the path URL of "/" (not BootNode's: says whether it is the reference URL alone) */
		if (ref != NULL) {
			memset(values, 0, sizeof(values));
			returned = 0;
			flags = 0;
			said = values_flags(root, 3, &returned, values, 0x1ffffULL, &flags, &error);
			error_text(error, b, sizeof(b));
			say("  info step 3 on the path URL /: call said %s, flags 0x%llx%s%s", said ? "yes" : "no",
			    (unsigned long long)flags, error != NULL ? ", error " : "", error != NULL ? b : "");
			if ((returned & 1) != 0 && values[0] != 0) {
				CFRelease((CFTypeRef)(uintptr_t)values[0]);
			}
			release_error(&error);
		}
	} else {
		say("  step 3: _CFURLCopyResourcePropertyValuesAndFlags not found (skipped)");
	}
	/*
	 * The root volume's valid attribute list as CoreServicesInternal's initGlobalsOnce asks it (it ANDs every URL
	 * property request with it; its base group needs all of common 0x79c0d, ACCTIME 0x1000 among them).
	 */
	{
		struct attrlist al;
		struct {
			uint32_t length;
			vol_attributes_attr_t attributes;
		} __attribute__((packed)) vbuf;

		memset(&al, 0, sizeof(al));
		memset(&vbuf, 0, sizeof(vbuf));
		al.bitmapcount = ATTR_BIT_MAP_COUNT;
		al.volattr = ATTR_VOL_INFO | ATTR_VOL_ATTRIBUTES;
		if (getattrlist("/", &al, &vbuf, sizeof(vbuf), FSOPT_ATTR_CMN_EXTENDED) == 0) {
			uint32_t c = vbuf.attributes.validattr.commonattr;

			say("  info getattrlist / vol ATTRIBUTES: valid common 0x%x vol 0x%x dir 0x%x file 0x%x ext 0x%x; "
			    "base group's 0x79c0d %s (missing 0x%x)", (unsigned)c, (unsigned)vbuf.attributes.validattr.volattr,
			    (unsigned)vbuf.attributes.validattr.dirattr, (unsigned)vbuf.attributes.validattr.fileattr,
			    (unsigned)vbuf.attributes.validattr.forkattr, (c & 0x79c0d) == 0x79c0d ? "all there" : "NOT all there",
			    (unsigned)(0x79c0d & ~c));
		} else {
			say("  info getattrlist / vol ATTRIBUTES: errno %d", errno);
		}
	}
	/* 4 TFSVolumeInfo::InitializeFileSystemVolume: _CFURLGetVolumePropertyFlags, this mask (0x20fd767d4) */
	if (volume_flags != NULL) {
		uint64_t flags = 0;

		if (volume_flags(url, 0x2323ca00000002cfULL, &flags, &error) || error == NULL) {
			step(4, "InitializeFileSystemVolume (volume flags 0x2323ca00000002cf)", 1, "0x%llx", (unsigned long long)flags);
		} else {
			error_text(error, b, sizeof(b));
			step(4, "InitializeFileSystemVolume (volume flags 0x2323ca00000002cf)", 0, "(%s)", b);
		}
		release_error(&error);
	} else {
		say("  step 4: _CFURLGetVolumePropertyFlags not found (skipped)");
	}
	/*
	 * 5 TCFURLInfo::GetVolumeInfoRecord (0x20fd79778), its questions one by one: the two getattrlist (errors only
	 * clear bits of the record), the volume flags (fatal with an error), the type name (not fatal), the available
	 * capacity (fatal with an error; nil and 0 are taken: rounded up to 4096, 0 stays 0).
	 */
	e = volattr_exact(ATTR_VOL_CAPABILITIES, FSOPT_NOFOLLOW, 0x24);
	say("  step 5 GetVolumeInfoRecord getattrlist vol CAPABILITIES (not fatal): %s %d", e == 0 ? "ok" : "errno", e);
	e = volattr_exact(ATTR_VOL_ATTRIBUTES, FSOPT_NOFOLLOW | FSOPT_ATTR_CMN_EXTENDED, 0x2c);
	say("  step 5 GetVolumeInfoRecord getattrlist vol ATTRIBUTES (not fatal): %s %d", e == 0 ? "ok" : "errno", e);
	if (volume_flags != NULL) {
		uint64_t flags = 0;

		if (volume_flags(url, 0x250b885000000001ULL, &flags, &error) || error == NULL) {
			step(5, "GetVolumeInfoRecord (volume flags 0x250b885000000001)", 1, "0x%llx", (unsigned long long)flags);
		} else {
			error_text(error, b, sizeof(b));
			step(5, "GetVolumeInfoRecord (volume flags 0x250b885000000001)", 0, "(%s)", b);
		}
		release_error(&error);
	}
	if (CFURLCopyResourcePropertyForKey(url, kCFURLVolumeTypeNameKey, &value, NULL) && value != NULL) {
		url_text(value, a, sizeof(a));
		say("  step 5 GetVolumeInfoRecord volume type name (not fatal): %s", a);
	} else {
		say("  step 5 GetVolumeInfoRecord volume type name (not fatal): none");
	}
	if (value != NULL) {
		CFRelease(value);
		value = NULL;
	}
	if (CFURLCopyResourcePropertyForKey(url, kCFURLVolumeAvailableCapacityKey, &value, &error) || error == NULL) {
		long long n = -1;

		if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
			CFNumberGetValue((CFNumberRef)value, kCFNumberSInt64Type, &n);
			step(5, "GetVolumeInfoRecord (available capacity)", 1, "%lld bytes", n);
		} else {
			step(5, "GetVolumeInfoRecord (available capacity)", 1, "nil, no error (taken as it is)");
		}
	} else {
		error_text(error, b, sizeof(b));
		step(5, "GetVolumeInfoRecord (available capacity)", 0, "(%s)", b);
	}
	if (value != NULL) {
		CFRelease(value);
		value = NULL;
	}
	release_error(&error);
	/* ... and Apple's GetVolumeInfoRecord itself, on the same URL (the BootURL), its OSStatus */
	if (volume_info_record != NULL) {
		struct HKVolumeInfoRecord rec;
		int status;

		memset(&rec, 0, sizeof(rec));
		status = volume_info_record(url, &rec);
		step(5, "GetVolumeInfoRecord (Apple's own)", status == 0, "status %d, flags 0x%x, capacity %llu", status,
		    (unsigned)rec.flags, (unsigned long long)rec.capacity);
		if (rec.type_name != NULL) {
			CFRelease((CFTypeRef)rec.type_name);
		}
	} else {
		say("  step 5 GetVolumeInfoRecord (Apple's own): not found in this DesktopServicesPriv (skipped)");
	}
	/*
	 * Not BootNode's questions: which attributes the kernel returns for "/" -- as CoreServicesInternal's
	 * MountInfoPrepare asks them (PACK_INVAL: missing ones are packed empty), and the ones the r7 lines asked.
	 */
	returned_line("as MountInfoPrepare asks", ATTR_CMN_CRTIME,
	    ATTR_VOL_INFO | ATTR_VOL_ATTRIBUTES | ATTR_VOL_UUID | ATTR_VOL_CAPABILITIES | ATTR_VOL_NAME,
	    FSOPT_NOFOLLOW | FSOPT_PACK_INVAL_ATTRS);
	returned_line("sizes, counts, quota, reserved, dates", ATTR_CMN_CRTIME | ATTR_CMN_MODTIME,
	    ATTR_VOL_INFO | ATTR_VOL_SIZE | ATTR_VOL_SPACEFREE | ATTR_VOL_SPACEAVAIL | ATTR_VOL_FILECOUNT | ATTR_VOL_DIRCOUNT |
	    ATTR_VOL_MAXOBJCOUNT | ATTR_VOL_QUOTA_SIZE | ATTR_VOL_RESERVED_SIZE, FSOPT_NOFOLLOW);
	icloud_names();
	if (first_fail[0] != 0) {
		say("  verdict: BootNode() stops at %s", first_fail);
	} else {
		say("  verdict: every step answers here -- the refusal is not in these questions (asked once, earlier, "
		    "in another state, or in TNode::CreateNode / TNode's making)");
	}
	if (ref != NULL) {
		CFRelease(ref);
	}
	CFRelease(root);
}

/*
 * BootNode()'s node with the reference its TNodePtr held (NULL for none). Nothing else is called while the
 * TNodePtr lives, so no unwinding is ever needed through it (-fno-exceptions: no C++ runtime in this library).
 */
static void *
copy_boot_node(void)
{
	HKNodePtr ptr = boot_node();
	void *node = ptr.node;

	ptr.node = NULL;
	return node;
}

/* 1 = the boot volume's node is there, 2 = it is missing, 0 = cannot tell (no BootNode() found: leave it to Apple) */
static int
boot_node_state(void)
{
	int state = boot_state;
	const char *what = "";

	if (state != 0 || boot_node == NULL) {
		return state;
	}
	{
		void *held = copy_boot_node();
		id finode = (id)held;

		/*
		 * What GetNodeFromPath reads is TNodeFromFINode(node): static_objc_cast<FIDSNode> then -asTNode
		 * (0x20fd74e94; nil for nil). Both are asked: a node without its TNode crashes the same way.
		 */
		if (finode == nil) {
			what = "TGlobalNodes::BootNode() is nil";
		} else if (![finode respondsToSelector:@selector(asTNode)]) {
			what = "BootNode()'s node has no -asTNode";
		} else if (((void *(*)(id, SEL))objc_msgSend)(finode, @selector(asTNode)) == NULL) {
			what = "BootNode()'s node has no TNode";
		}
		state = what[0] == 0 ? 1 : 2;
		if (held != NULL) {
			CFRelease((CFTypeRef)held);
		}
	}
	if (!__sync_bool_compare_and_swap(&boot_state, 0, state)) {
		return boot_state;      /* (another thread asked at the same time and has said it) */
	}
	if (state == 1) {
		say("the boot volume's node: there (On My iPhone is looked up as Apple's code does)");
		icloud_names();
	} else {
		say("the boot volume's node: MISSING (%s) -- file URLs are answered nil, "
		    "not looked up (Files would crash in TNode::GetNodeFromPath); why:", what);
		diagnose();
	}
	return state;
}

typedef id (*fs_node_fn)(id, SEL, id, unsigned int);

static id
new_fs_node(id self, SEL _cmd, id url, unsigned int options)
{
	if (url != nil && [url isKindOfClass:[NSURL class]] && [(NSURL *)url isFileURL] && boot_node_state() == 2) {
		return nil;
	}
	return ((fs_node_fn)old_fs_node)(self, _cmd, url, options);
}

/* TGlobalNodes::BootNode() in the DesktopServicesPriv this process has, if it is the one read (else NULL) */
static boot_node_fn
find_boot_node(char *why, size_t size)
{
	uint32_t i, n = _dyld_image_count();

	for (i = 0; i < n; i++) {
		const char *name = _dyld_get_image_name(i);
		const struct mach_header *header;
		const uint32_t *code;
		size_t len;

		if (name == NULL || (len = strlen(name)) < 20 || strcmp(name + len - 20, "/DesktopServicesPriv") != 0) {
			continue;
		}
		header = _dyld_get_image_header(i);
		if (header == NULL) {
			break;
		}
		code = (const uint32_t *)(const void *)((const char *)header + BOOTNODE_OFFSET);
		if (memcmp(code, bootnode_code, sizeof(bootnode_code)) != 0) {
			snprintf(why, size, "DesktopServicesPriv+0x%x is not TGlobalNodes::BootNode() of 24A437 (0x%08x 0x%08x ...)",
			    BOOTNODE_OFFSET, code[0], code[1]);
			return NULL;
		}
		/* (the diagnosis' own use only: left NULL unless its first ten instructions are the ones read) */
		if (memcmp((const char *)header + VOLINFO_OFFSET, volinfo_code, sizeof(volinfo_code)) == 0) {
			volume_info_record = (volume_info_record_fn)(uintptr_t)((const char *)header + VOLINFO_OFFSET);
		}
		return (boot_node_fn)(uintptr_t)code;
	}
	snprintf(why, size, "DesktopServicesPriv is not loaded");
	return NULL;
}

static void
hook(void)
{
	Class finode;
	Method m;
	char why[200] = "";

	if (hooked) {
		return;
	}
	finode = objc_getClass("FINode");
	if (finode == Nil) {
		return;         /* (not loaded yet: the image callback tries again) */
	}
	if (__sync_lock_test_and_set(&hooked, 1)) {
		return;
	}
	boot_node = find_boot_node(why, sizeof(why));
	if (boot_node == NULL) {
		say("guard OFF: %s; Files as without this library", why);
		return;
	}
	m = class_getClassMethod(finode, @selector(fileSystemNodeFromURL:options:));
	if (m == NULL) {
		boot_node = NULL;
		say("guard OFF: no +[FINode fileSystemNodeFromURL:options:]; Files as without this library");
		return;
	}
	old_fs_node = method_setImplementation(m, (IMP)new_fs_node);
	say("guard on: +[FINode fileSystemNodeFromURL:options:] hooked, the boot volume's node asked first");
}

static void
image_added(const struct mach_header *header, intptr_t slide)
{
	(void)header;
	(void)slide;
	if (!hooked && objc_getClass("FINode") != Nil) {
		hook();
	}
}

__attribute__((constructor)) static void
start(void)
{
	hook();
	if (!hooked) {
		_dyld_register_func_for_add_image(image_added);
	}
}
