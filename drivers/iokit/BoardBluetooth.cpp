/*
 * The IORegistry service bluetoothd finds a controller by. bluetoothd (Darwin 27 as 16.7) looks for a service named
 * "marconi-bt", then "bluetooth" (IOServiceNameMatching), and leaves at once without one ("No bluetooth on this
 * device."). From it it reads:
 *   local-mac-address   the controller's address, 6 bytes, as written (FindLocalMacAddress)
 *   transport-encoding  4 bytes: 1 is "H4", 3 "H4BC"; both go through the kernel control com.apple.uart.sk.bluetooth and a
 *                       Skywalk channel (bsd/dev/board/bt_host.c); without BT_HCI_TRANSPORT in its environment it goes by
 *                       this. H4 is what the iOS 16.5 port ran this controller with (BT_HCI_TRANSPORT=H4:POSIX) and has no
 *                       sleep handshake; H4BC closes /dev/btwake and waits for the line before the AP sleeps, and ends
 *                       bluetoothd ("transportBusy for too long!") when a write is still under way a second later. In
 *                       24A437's bluetoothd nothing else tells the two apart (read: every use of the value).
 *                       boot-arg bt_transport=N: another
 *   transport-speed     4 bytes: the UART's speed it then asks for
 * and Settings' Bluetooth (BluetoothManager) attaches only once the service is there. The address is the one the
 * loader put into the device tree for MobileGestalt (/chosen mac-address-bluetooth0): the same in both places.
 *
 * As HakiOS's MediaTek port and the OnePlus Nord 2 port of iOS built on it found (frxncyyy/ios-denniz, piece 0722,
 * Apple Public Source License 2.0).
 */
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>

/* (declared for C in include/board/bt.h, which the IOKit side's include paths do not reach) */
extern "C" int board_bt_publish(void);
extern "C" void board_bt_set_address(const uint8_t address[6]);
extern "C" void board_bt_unpublish(void);

class BoardBluetooth : public IOService
{
	OSDeclareDefaultStructors(BoardBluetooth);
};

OSDefineMetaClassAndStructors(BoardBluetooth, IOService);

static BoardBluetooth * published;
static uint8_t controllers_own[6];      /* the controller's address, where its driver read it */

void
board_bt_set_address(const uint8_t address[6])
{
	memcpy(controllers_own, address, sizeof(controllers_own));
}

/* the address the loader gave the phone's Bluetooth: true when it is there and not all zeros */
static bool
loader_address(uint8_t address[6])
{
	IORegistryEntry * chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
	OSData * data = chosen != NULL ? OSDynamicCast(OSData, chosen->getProperty("mac-address-bluetooth0")) : NULL;
	bool found = false;

	if (data != NULL && data->getLength() >= 6) {
		memcpy(address, data->getBytesNoCopy(), 6);
		found = (address[0] | address[1] | address[2] | address[3] | address[4] | address[5]) != 0;
	}
	OSSafeReleaseNULL(chosen);
	return found;
}

int
board_bt_publish(void)
{
	BoardBluetooth * made;
	IOService * platform;
	uint8_t address[6];
	uint32_t encoding = 1, speed = 3000000;
	bool own = false;

	if (published != NULL) {
		return 0;
	}
	PE_parse_boot_argn("bt_transport", &encoding, sizeof(encoding));
	for (unsigned i = 0; i < sizeof(controllers_own); i++) {
		own = own || controllers_own[i] != 0;
	}
	if (own) {
		memcpy(address, controllers_own, sizeof(address));
	} else if (!loader_address(address)) {
		IOLog("bt: no address in /chosen mac-address-bluetooth0: no service \"bluetooth\" (bluetoothd would leave)\n");
		return ENXIO;
	}
	made = OSTypeAlloc(BoardBluetooth);
	if ((platform = IOService::getPlatform()) == NULL || made == NULL || !made->init()) {
		OSSafeReleaseNULL(made);
		return ENOMEM;
	}
	made->setName("bluetooth");
	made->setProperty("local-mac-address", address, sizeof(address));
	made->setProperty("transport-encoding", &encoding, sizeof(encoding));
	made->setProperty("transport-speed", &speed, sizeof(speed));
	if (!made->attach(platform)) {
		made->release();
		return ENXIO;
	}
	if (!made->start(platform)) {
		made->detach(platform);
		made->release();
		return ENXIO;
	}
	made->registerService();
	published = made;
	IOLog("bt: service \"bluetooth\" registered (%s address %02x:%02x:..., transport %u)\n", own ? "the controller's" : "the loader's",
	    address[0], address[1], encoding);
	return 0;
}

/* the service taken away (board_bt_start could not finish): bluetoothd is not to find a controller with nothing behind it */
void
board_bt_unpublish(void)
{
	if (published != NULL) {
		published->terminate(kIOServiceSynchronous);
		OSSafeReleaseNULL(published);
	}
}
