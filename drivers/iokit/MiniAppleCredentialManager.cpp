/*
 * MiniAppleCredentialManager: a stand-in for Apple's AppleCredentialManager, the kernel extension
 * that holds LocalAuthentication's authentication contexts (coreauthd, Settings' passcode screens
 * and every app that asks "is this the owner?" reach it through libACM).
 *
 * It describes the one situation MiniAppleKeyStore.cpp describes: a device with no passcode.
 * Without the service libACM cannot make a context at all, coreauthd answers every policy with an
 * internal error, and Photos takes that to mean a passcode has to be entered: Hidden and Recently
 * Deleted ask for a passcode that was never set, and "View Album" does nothing. With it, a context
 * is only a name, no credential is ever held, no variable has a value, and the device owner's
 * policy is answered "not satisfied: it needs a passcode" -- which coreauthd turns into "no
 * passcode is set" (LAErrorPasscodeNotSet), what an iPhone without a passcode answers, and Photos
 * opens the album. Nothing is ever answered as satisfied, and a command not listed here stays
 * unsupported, as it was with no service.
 *
 * Only while no passcode is set: the device passcode is our own (components/passcode/passcode.m, kept in
 * PASSCODE_STORE), and while that file is there no context is made, as before the service was
 * here -- so an album behind the passcode is never opened without it. (Asking for that passcode
 * here is not done yet.)
 *
 * The request (one structure method, selector 0): the magic 'DRCS', the command at byte 4, its
 * arguments from byte 8 (a 16-byte context first where the command takes one). Requests may carry
 * a credential, so nothing of them but the command is logged.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <sys/systm.h>
#include <sys/vnode.h>

extern "C" {
#include <sys/random.h>
}

#include "MiniDrivers.h"

enum {
	kACMMethodCommand       = 0,    /* a command in, its answer out */
	kACMMethodLogLevel      = 2,    /* out: one scalar, the kext's log level */
};

enum {
	kACMContextDelete               = 0x02, /* no answer */
	kACMContextVerifyPolicy         = 0x03, /* out: satisfied (u32), then the requirement that would satisfy it */
	kACMContextAddCredential        = 0x05, /* no answer: there is nothing to verify a credential against */
	kACMRemoveCredentialsByType     = 0x06, /* no answer */
	kACMRemoveCredentialsByScope    = 0x09, /* no answer */
	kACMContextGetExternalForm      = 0x13, /* no answer: the external form is the context's name */
	kACMGetEnvironmentVariable      = 0x19, /* out: the value, 4 bytes */
	kACMContextCreate               = 0x24, /* out: 21 bytes */
	kACMContextGetData              = 0x29, /* out: 4 bytes */
	kACMSEPControl                  = 0x33, /* out: a length (u32) and that many bytes */
	kACMContextCreateWithFlags      = 0x34, /* as kACMContextCreate */
};

static const uint8_t kACMMagic[4] = { 'D', 'R', 'C', 'S' };
#define kACMHeader              8       /* magic, command, two bytes, version */
#define kACMContextSize         16

/*
 * A new context, as libACM reads it: its 16-byte name, a flag byte, and 4 bytes it keeps in the
 * context. The name is random so that two contexts never share one; it guards nothing.
 */
#define kACMContextAnswer       21

/*
 * The answer to verifying a device owner's policy here: not satisfied, then the one requirement
 * that would satisfy it as libACM unpacks a requirement -- type 1 (a passcode), state 1 (not met),
 * 1, then 4 bytes of data, 0. coreauthd hands that requirement to its passcode mechanism, which
 * finds no passcode set.
 */
static const uint32_t kACMNeedsPasscode[6] = { 0, 1, 1, 1, 4, 0 };

/* The Stolen Device Protection ratchet's "configuration and status": 0x200 bytes, all zero = never started. */
#define kACMRatchetStateSize    0x200

static uint64_t gACMLogged[4];          /* commands already reported */

/* The device passcode's file (components/passcode/passcode.m): there = a passcode is set. */
#define PASSCODE_STORE          "/private/var/mobile/Library/Preferences/com.hakios.passcode.plist"

static bool
passcodeSet(void)
{
	vnode_t vp = NULLVP;

	if (vnode_lookup(PASSCODE_STORE, 0, &vp, vfs_context_current()) != 0) {
		return false;
	}
	vnode_put(vp);
	return true;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class AppleCredentialManager : public IOService
{
	OSDeclareDefaultStructors(AppleCredentialManager);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleCredentialManager, IOService);

bool
AppleCredentialManager::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "AppleCredentialManagerUserClient");
	setName("AppleCredentialManager");
	registerService();
	return true;
}

class AppleCredentialManagerUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(AppleCredentialManagerUserClient);

	static IOReturn answer(IOExternalMethodArguments * args, const void * bytes, size_t length);
	static IOReturn command(IOExternalMethodArguments * args);

public:
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleCredentialManagerUserClient, IOUserClient);

IOReturn
AppleCredentialManagerUserClient::clientClose(void)
{
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

/* A structure answer (empty for length 0); a big buffer on the other side arrives as a memory descriptor. */
IOReturn
AppleCredentialManagerUserClient::answer(IOExternalMethodArguments * args, const void * bytes, size_t length)
{
	if (args->structureOutputDescriptor != NULL) {
		IOMemoryDescriptor * out = args->structureOutputDescriptor;
		IOReturn ret = kIOReturnSuccess;

		if (out->getLength() < length) {
			return kIOReturnNoSpace;
		}
		if (length != 0) {
			ret = out->prepare();
			if (ret == kIOReturnSuccess) {
				out->writeBytes(0, bytes, length);
				out->complete();
			}
		}
		if (ret == kIOReturnSuccess) {
			args->structureOutputDescriptorSize = (uint32_t) length;
		}
		return ret;
	}
	if (length != 0 && (args->structureOutput == NULL || args->structureOutputSize < length)) {
		return kIOReturnNoSpace;
	}
	if (length != 0) {
		memcpy(args->structureOutput, bytes, length);
	}
	args->structureOutputSize = (uint32_t) length;
	return kIOReturnSuccess;
}

/* Whether the policy named after the context is one of the device owner's (DeviceOwnerAuthentication, ...WithBiometrics, ...). */
static bool
deviceOwnerPolicy(const uint8_t * in, size_t size)
{
	static const char prefix[] = "DeviceOwnerAuthentication";
	const size_t at = kACMHeader + kACMContextSize;

	if (size <= at || memchr(in + at, 0, size - at) == NULL) {
		return false;
	}
	return strncmp((const char *) in + at, prefix, sizeof(prefix) - 1) == 0;
}

/*
 * SEPControl: after the context, a parameter count and that many parameters (type u32, length u32,
 * bytes), then the input's length (u32) and the input. The ratchet's state ({1, 2, 0}) is answered
 * all zero; anything else empty. False where the request does not hold together.
 */
static bool
sepControlLength(const uint8_t * in, size_t size, uint32_t * length)
{
	size_t at = kACMHeader + kACMContextSize;
	uint32_t count, input, code, operation;

#define ACM_WORD(v) do { if (size < 4 || at > size - 4) return false; memcpy(&(v), in + at, 4); at += 4; } while (0)
	ACM_WORD(count);
	for (uint32_t i = 0; i < count; i++) {
		uint32_t type, bytes;
		ACM_WORD(type);
		ACM_WORD(bytes);
		(void) type;
		if (bytes > size - at) {
			return false;
		}
		at += bytes;
	}
	ACM_WORD(input);
	if (input > size - at) {
		return false;
	}
	*length = 0;
	if (input == 12) {
		ACM_WORD(code);
		ACM_WORD(operation);
		if (code == 1 && operation == 2) {
			*length = kACMRatchetStateSize;
		}
	}
#undef ACM_WORD
	return true;
}

IOReturn
AppleCredentialManagerUserClient::command(IOExternalMethodArguments * args)
{
	const uint8_t * in = (const uint8_t *) args->structureInput;
	size_t size = args->structureInputSize;
	static const uint32_t zero = 0;
	uint8_t which;

	if (in == NULL || size < kACMHeader || memcmp(in, kACMMagic, sizeof(kACMMagic)) != 0) {
		return kIOReturnBadArgument;
	}
	which = in[4];
	if ((gACMLogged[which / 64] & (1ULL << (which % 64))) == 0) {
		gACMLogged[which / 64] |= 1ULL << (which % 64);
		IOLog("MiniAppleCredentialManager: command 0x%02x (first)\n", which);
	}

	switch (which) {
	case kACMContextCreate:
	case kACMContextCreateWithFlags: {
		uint8_t context[kACMContextAnswer];
		IOReturn ret;

		if (passcodeSet()) {
			/* a passcode is set: no context, as with no service at all */
			return kIOReturnUnsupported;
		}
		bzero(context, sizeof(context));
		read_random(context, kACMContextSize);
		ret = answer(args, context, sizeof(context));
		bzero(context, sizeof(context));
		return ret;
	}
	case kACMContextDelete:
	case kACMContextAddCredential:
	case kACMRemoveCredentialsByType:
	case kACMRemoveCredentialsByScope:
	case kACMContextGetExternalForm:
		return answer(args, NULL, 0);
	case kACMGetEnvironmentVariable:
	case kACMContextGetData:
		return answer(args, &zero, sizeof(zero));
	case kACMContextVerifyPolicy:
		if (!deviceOwnerPolicy(in, size)) {
			return kIOReturnUnsupported;
		}
		return answer(args, kACMNeedsPasscode, sizeof(kACMNeedsPasscode));
	case kACMSEPControl: {
		uint32_t length = 0;
		uint8_t * buf;
		IOReturn ret;

		if (!sepControlLength(in, size, &length)) {
			return kIOReturnBadArgument;
		}
		buf = (uint8_t *) IOMallocZeroData(4 + length);
		if (buf == NULL) {
			return kIOReturnNoMemory;
		}
		memcpy(buf, &length, 4);
		ret = answer(args, buf, 4 + length);
		IOFreeData(buf, 4 + length);
		return ret;
	}
	default:
		return kIOReturnUnsupported;
	}
}

IOReturn
AppleCredentialManagerUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	switch (selector) {
	case kACMMethodLogLevel:
		if (args->scalarOutput == NULL || args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		args->scalarOutput[0] = 0;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;
	case kACMMethodCommand:
		return command(args);
	default:
		return kIOReturnUnsupported;
	}
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

void
MiniAppleCredentialManagerStart(void)
{
	/* libACM looks for it by class (IOServiceMatching("AppleCredentialManager")) and opens type 0 */
	IOService * resources = IOService::getResourceService();
	AppleCredentialManager * acm = OSTypeAlloc(AppleCredentialManager);

	if (resources == NULL || acm == NULL || !acm->init() || !acm->attach(resources)) {
		OSSafeReleaseNULL(acm);
		IOLog("MiniAppleCredentialManager: cannot create the service\n");
		return;
	}
	if (!acm->start(resources)) {
		acm->detach(resources);
	}
	acm->release();
}
