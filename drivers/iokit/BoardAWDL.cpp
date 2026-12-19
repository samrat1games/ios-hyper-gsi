// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * BoardAWDL: awdl0's registry entry and its user client, for iOS 27's wifip2pd (bsd/dev/board/awdl0.c is the rest).
 *
 * Ported from OneiOS's kernel/patches/oneios-hosted/net/OneiOSAwdl.cpp (github.com/akshaynexus/OneiOS at 8e4f942e,
 * BSD-2-Clause-Patent), itself from brunostjohn/ios-on-switch-lmao (drivers/SwitchWLAN/SwitchWLANAwdl.cpp). NOTICE.md.
 *
 * wifip2pd finds awdl0 by a service whose IO80211InterfaceRole is "AirLink" and opens a user client on it:
 *   selector 0  an Apple80211 get passed through (the request's type and value at the end of its 0x28-byte trailer);
 *   selector 1  "use the user client when possible": no (the requests stay ioctls on awdl0);
 *   selector 5  "events through the user client": yes;   selector 7  "DriverKit": no;
 *   selector 3/4 start/stop watching the event ring;      selector 2  the wake-up (an async reference);
 *   memory type 1: the 64 KiB event ring, read-only;      type 2: its read/write offsets, read-write.
 * Every state is awdl0.c's, under its lock; this file holds none of its own while it calls there.
 */
#include <IOKit/IOBSD.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <stdarg.h>

#include "../../bsd/dev/board/awdl_link.h"

#define AWDL_ROLE               "AirLink"
#define AWDL_CLIENT_PROCESS     "wifip2pd,wifid"
#define AWDL_CLIENT_ENTITLEMENT "com.apple.wifi_awdl.event_monitor"

static IOBufferMemoryDescriptor *gRingMemory, *gStateMemory;

extern "C" void loader_log_line(const char *line);     /* (osfmk/arm64/loader_return.c: the log seen while the phone runs) */

static void __printflike(1, 2)
say(const char *format, ...)
{
	char line[200];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	loader_log_line(line);
	IOLog("%s", line);
}

class BoardAWDLUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(BoardAWDLUserClient);

public:
	virtual IOReturn clientClose() APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments, IOExternalMethodDispatch *dispatch,
	    OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;

	static void wake(uint64_t reference[8])
	{
		sendAsyncResult64(reference, kIOReturnSuccess, NULL, 0);
	}

private:
	IOReturn passthrough(IOExternalMethodArguments *a);
};

OSDefineMetaClassAndStructors(BoardAWDLUserClient, IOUserClient);

IOReturn
BoardAWDLUserClient::clientClose()
{
	board_awdl_uc_closed(this);
	terminate();
	return kIOReturnSuccess;
}

IOReturn
BoardAWDLUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory)
{
	IOBufferMemoryDescriptor *md = type == 1 ? gRingMemory : type == 2 ? gStateMemory : NULL;

	if (md == NULL) {
		return kIOReturnBadArgument;
	}
	md->retain();
	*memory = md;
	*options = type == 1 ? kIOMapReadOnly : 0;
	return kIOReturnSuccess;
}

IOReturn
BoardAWDLUserClient::passthrough(IOExternalMethodArguments *a)
{
	uint32_t size = a->structureInputDescriptor != NULL ? (uint32_t)a->structureInputDescriptor->getLength() : a->structureInputSize;
	uint8_t head[8], trailer[0x28], out[512];
	uint32_t command = 0, length = 0, capacity;
	int32_t type = 0, value = 0;
	int e;

	if (size < 0x30 + 8 || size > 0x40000) {
		return kIOReturnBadArgument;
	}
	if (a->structureInputDescriptor != NULL) {
		IOMemoryDescriptor *md = a->structureInputDescriptor;
		bool ok;

		if (md->prepare() != kIOReturnSuccess) {
			return kIOReturnVMError;
		}
		ok = md->readBytes(0, head, 8) == 8 && md->readBytes(size - 0x28, trailer, 0x28) == 0x28;
		md->complete();
		if (!ok) {
			return kIOReturnVMError;
		}
	} else {
		memcpy(head, a->structureInput, 8);
		memcpy(trailer, (const uint8_t *)a->structureInput + size - 0x28, 0x28);
	}
	memcpy(&command, head, 4);
	memcpy(&type, trailer + 0x10, 4);
	memcpy(&value, trailer + 0x14, 4);
	if (command != 0xc02869c9u) {           /* SIOCGA80211 */
		return kIOReturnUnsupported;
	}
	bzero(out, sizeof(out));
	capacity = a->structureOutputSize < sizeof(out) ? a->structureOutputSize : sizeof(out);
	e = board_awdl_uc_get(type, &value, out, &length, capacity);
	if (e) {
		return kIOReturnUnsupported;
	}
	memcpy(a->structureOutput, out, length);
	a->structureOutputSize = length;
	return kIOReturnSuccess;
}

IOReturn
BoardAWDLUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *, OSObject *, void *)
{
	static unsigned said;

	if (said++ < 24) {
		say("BoardAWDL: selector %u\n", selector);
	}
	switch (selector) {
	case 0:
		return passthrough(a);
	case 1:
	case 5:
	case 7:
		if (a->structureOutputSize < 1 || a->structureOutput == NULL) {
			return kIOReturnBadArgument;
		}
		*(uint8_t *)a->structureOutput = (uint8_t)(selector == 5);
		a->structureOutputSize = 1;
		return kIOReturnSuccess;
	case 3:
	case 4:
		board_awdl_uc_monitor(this, selector == 3);
		return kIOReturnSuccess;
	case 2: {
		uint64_t reference[8];

		if (a->asyncReference == NULL || a->asyncReferenceCount < kOSAsyncRef64Count) {
			return kIOReturnBadArgument;
		}
		bcopy(a->asyncReference, reference, sizeof(reference));
		board_awdl_uc_arm(this, reference);
		return kIOReturnSuccess;
	}
	default:
		return kIOReturnUnsupported;
	}
}

class BoardAWDLInterface : public IOService
{
	OSDeclareDefaultStructors(BoardAWDLInterface);

public:
	virtual IOReturn newUserClient(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **handler)
	APPLE_KEXT_OVERRIDE
	{
		bool entitled, admin;
		BoardAWDLUserClient *client;

		if (type != 0) {
			return kIOReturnBadArgument;
		}
		entitled = IOTaskHasEntitlement(task, AWDL_CLIENT_ENTITLEMENT);
		admin = IOUserClient::clientHasPrivilege(security, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
		say("BoardAWDL: a user client is asked for (entitled %d, administrator %d)\n", entitled, admin);
		if (!entitled && !admin) {
			return kIOReturnNotPrivileged;
		}
		client = OSTypeAlloc(BoardAWDLUserClient);
		if (client == NULL || !client->initWithTask(task, security, type, properties)) {
			OSSafeReleaseNULL(client);
			return kIOReturnNoMemory;
		}
		if (!client->attach(this)) {
			client->release();
			return kIOReturnError;
		}
		if (!client->start(this)) {
			client->detach(this);
			client->release();
			return kIOReturnError;
		}
		*handler = client;
		return kIOReturnSuccess;
	}
};

OSDefineMetaClassAndStructors(BoardAWDLInterface, IOService);

extern "C" int
BoardAWDLRingMemory(void **ring, uint32_t ring_size, volatile uint32_t **state)
{
	const IOOptionBits options = (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryKernelUserShared;

	if (gRingMemory == NULL) {
		gRingMemory = IOBufferMemoryDescriptor::withOptions(options, ring_size, PAGE_SIZE);
	}
	if (gStateMemory == NULL) {
		gStateMemory = IOBufferMemoryDescriptor::withOptions(options, PAGE_SIZE, PAGE_SIZE);
	}
	if (gRingMemory == NULL || gStateMemory == NULL) {
		return -1;
	}
	bzero(gStateMemory->getBytesNoCopy(), PAGE_SIZE);
	*ring = gRingMemory->getBytesNoCopy();
	*state = (volatile uint32_t *)gStateMemory->getBytesNoCopy();
	return 0;
}

extern "C" void
BoardAWDLWake(uint64_t reference[8])
{
	BoardAWDLUserClient::wake(reference);
}

extern "C" void
BoardAWDLForget(uint64_t reference[8])
{
	(void)reference;        /* (the reference holds no right of its own here: the port goes with the client) */
}

extern "C" void *
BoardAWDLPublish(const char *name, unsigned unit, const uint8_t mac[6])
{
	BoardAWDLInterface *s = OSTypeAlloc(BoardAWDLInterface);
	IOService *platform = IOService::getPlatform();
	OSNumber *n;
	OSData *m;

	if (s == NULL || platform == NULL || !s->init()) {
		OSSafeReleaseNULL(s);
		return NULL;
	}
	s->setName(name);
	s->setProperty("IOInterfaceName", name);
	s->setProperty("BSD Name", name);
	s->setProperty("IOInterfaceNamePrefix", "awdl");
	s->setProperty("IO80211InterfaceRole", AWDL_ROLE);
	s->setProperty("IO80211VirtualInterfaceRole", AWDL_ROLE);
	s->setProperty("NativeSandboxGrantProcess", AWDL_CLIENT_PROCESS);
	if ((n = OSNumber::withNumber((unsigned long long)unit, 32)) != NULL) {
		s->setProperty("IOInterfaceUnit", n);
		n->release();
	}
	if ((n = OSNumber::withNumber(6ULL, 32)) != NULL) {        /* IFT_ETHER */
		s->setProperty("IOInterfaceType", n);
		n->release();
	}
	if ((m = OSData::withBytes(mac, 6)) != NULL) {
		s->setProperty("IOMACAddress", m);
		m->release();
	}
	if (!s->attach(platform)) {
		s->release();
		return NULL;
	}
	if (!s->start(platform)) {
		s->detach(platform);
		s->release();
		return NULL;
	}
	s->registerService();
	return s;
}

extern "C" void
BoardAWDLSetMAC(void *service, const uint8_t mac[6])
{
	OSData *m = OSData::withBytes(mac, 6);

	if (m != NULL) {
		((IOService *)service)->setProperty("IOMACAddress", m);
		m->release();
	}
}

extern "C" void
BoardAWDLUnpublish(void *service)
{
	IOService *s = (IOService *)service;

	s->terminate();
	s->release();
}
