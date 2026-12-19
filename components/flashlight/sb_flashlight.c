/*
 * The flashlight's Control Center button and lock-screen button on popsicle, built into SpringBoard (libhakios-sb.dylib;
 * 2026-11-24: was the tweak Enable Flashlight 1.3, com.ioshyper.flashlight, checked by the user on the phone -- "the flashlight
 * button works now" -- and moved into the system at the user's wish). The kernel's light (torch=3, drivers/board/torch.c)
 * is reached through AVFlashlight, as /hakios/bin/torch_test reaches it; SpringBoard's own way to it did not work here:
 *
 *  - SBUIFlashlightController (SpringBoardUI) makes its AVFlashlight asynchronously and only works once
 *    _main_configureWithFlashlight: has handed it one; SpringBoard never got that far (cameracaptured not ready when it
 *    asked). Some seconds after SpringBoard starts, an AVFlashlight is made here (on a background queue) and given to the
 *    controller if it has none; it is kept as ours either way.
 *  - On iOS 27 Control Center's flashlight is a slider module and the lock screen's a quick action; both decide on/off from
 *    -[SBUIFlashlightController level], which here never read 0, so every tap meant "off". ONE truth here, `lit`: level
 *    reads 0 while off; setLevel: / turnFlashlightOn/OffForReason: switch the light through our AVFlashlight (power on +
 *    level 1, or level 0 + power off) and then let Apple's code update the module and the island; a _turnPowerOff while
 *    lit is a stray one and is swallowed; the controller is always available.
 *  - The older button module (CCUIFlashlightModuleViewController, FlashlightModule.bundle, loaded when Control Center first
 *    needs it: looked for every 2 s): its tap drives the AVFlashlight the same way, and it is always told "available" (the
 *    button came grey on some boots).
 *
 * Only where the kernel has a light: boot-arg torch=3. Methods replaced through the Objective-C runtime (no ElleKit). Lines
 * on /dev/console: "flashlight: ...".
 */
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

static void
fl_say(const char *format, ...)
{
	static int said;
	char line[400];
	int n = snprintf(line, sizeof(line), "flashlight: ");
	va_list ap;

	if (said++ > 80) {
		return;
	}
	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) {
		n = sizeof(line) - 2;
	}
	line[n++] = '\n';
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
	if (fd >= 0) {
		write(fd, line, (size_t)n);
		close(fd);
	}
}

#define MSG(ret, ...)   ((ret (*)(__VA_ARGS__))objc_msgSend)

/* A method of `cls` itself replaced (added first if it was only inherited); the one that was there in *orig. */
static bool
fl_replace(Class cls, const char *name, IMP mine, IMP *orig)
{
	SEL sel = sel_registerName(name);
	Method m = cls != Nil ? class_getInstanceMethod(cls, sel) : NULL;

	if (m == NULL) {
		return false;
	}
	*orig = method_getImplementation(m);
	if (!class_addMethod(cls, sel, mine, method_getTypeEncoding(m))) {
		method_setImplementation(class_getInstanceMethod(cls, sel), mine);
	}
	return true;
}

static id own_flashlight;               /* the AVFlashlight made here (kept: retained by hand) */
static bool lit;

static id
controller_flashlight(id controller)
{
	Ivar ivar = class_getInstanceVariable(object_getClass(controller), "_flashlight");

	return ivar != NULL ? object_getIvar(controller, ivar) : nil;
}

static id
shared_controller(void)
{
	Class cls = objc_getClass("SBUIFlashlightController");

	return cls != Nil ? MSG(id, Class, SEL)(cls, sel_registerName("sharedInstance")) : nil;
}

/* the light on (power + level 1) or off (level 0 + power off) through an AVFlashlight */
static void
av_power(id av, bool on)
{
	id error = nil;

	if (av == nil) {
		return;
	}
	if (on) {
		BOOL p = MSG(BOOL, id, SEL, id *)(av, sel_registerName("turnPowerOnWithError:"), &error);
		BOOL l = MSG(BOOL, id, SEL, float, id *)(av, sel_registerName("setFlashlightLevel:withError:"), 1.0f, &error);
		fl_say("on (power %d, level %d)", p, l);
	} else {
		MSG(BOOL, id, SEL, float, id *)(av, sel_registerName("setFlashlightLevel:withError:"), 0.0f, &error);
		MSG(void, id, SEL)(av, sel_registerName("turnPowerOff"));
		fl_say("off");
	}
}

static void
give_controller_a_flashlight(void)
{
	id controller = shared_controller();

	if (controller == nil) {
		fl_say("no SBUIFlashlightController");
		return;
	}
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		Class av;
		id light;

		dlopen("/System/Library/Frameworks/AVFoundation.framework/AVFoundation", RTLD_LAZY);
		av = objc_getClass("AVFlashlight");
		light = av != Nil ? MSG(id, id, SEL)(MSG(id, Class, SEL)(av, sel_registerName("alloc")), sel_registerName("init")) : nil;
		if (light == nil) {
			fl_say("no AVFlashlight could be made");
			return;
		}
		fl_say("AVFlashlight made: available %d", MSG(BOOL, id, SEL)(light, sel_registerName("isAvailable")));
		dispatch_async(dispatch_get_main_queue(), ^{
			own_flashlight = light;     /* (alloc/init: ours to keep, never released) */
			if (controller_flashlight(controller) == nil &&
			    class_respondsToSelector(object_getClass(controller), sel_registerName("_main_configureWithFlashlight:"))) {
				MSG(void, id, SEL, id)(controller, sel_registerName("_main_configureWithFlashlight:"), light);
				fl_say("the controller given our AVFlashlight: its flashlight now %p", controller_flashlight(controller));
			}
		});
	});
}

/* ---- SBUIFlashlightController ------------------------------------------------------------------------------------- */

static IMP orig_level, orig_set_level, orig_on_for, orig_off_for, orig_off_power;

static unsigned long long
my_level(id self, SEL cmd)
{
	unsigned long long v = ((unsigned long long (*)(id, SEL))orig_level)(self, cmd);

	return !lit ? 0 : v != 0 ? v : 1;
}

static void
my_set_level(id self, SEL cmd, unsigned long long level)
{
	fl_say("setLevel %llu (was %s)", level, lit ? "on" : "off");
	lit = level != 0;
	av_power(own_flashlight, lit);
	((void (*)(id, SEL, unsigned long long))orig_set_level)(self, cmd, level);
}

static void
my_on_for(id self, SEL cmd, id reason)
{
	lit = true;
	av_power(own_flashlight, true);
	((void (*)(id, SEL, id))orig_on_for)(self, cmd, reason);
}

static void
my_off_for(id self, SEL cmd, id reason)
{
	lit = false;
	av_power(own_flashlight, false);
	((void (*)(id, SEL, id))orig_off_for)(self, cmd, reason);
}

static BOOL
my_available(__unused id self, __unused SEL cmd)
{
	return YES;
}

static void
my_off_power(id self, SEL cmd)
{
	if (lit) {
		return;         /* a stray one while the light is on: swallowed */
	}
	((void (*)(id, SEL))orig_off_power)(self, cmd);
}

/* ---- Control Center's button module (when it is loaded) -------------------------------------------------------- */

static IMP orig_tapped, orig_availability, orig_will_appear;

static void
my_tapped(id self, SEL cmd, id button, id event)
{
	id controller = shared_controller();
	id av = controller != nil && controller_flashlight(controller) != nil ? controller_flashlight(controller) : own_flashlight;

	if (av == nil) {
		((void (*)(id, SEL, id, id))orig_tapped)(self, cmd, button, event);
		return;
	}
	lit = !lit;
	av_power(av, lit);
}

static void
my_availability(id self, SEL cmd, __unused BOOL available)
{
	((void (*)(id, SEL, BOOL))orig_availability)(self, cmd, YES);
}

static void
my_will_appear(id self, SEL cmd, BOOL animated)
{
	((void (*)(id, SEL, BOOL))orig_will_appear)(self, cmd, animated);
	if (orig_availability != NULL) {
		((void (*)(id, SEL, BOOL))orig_availability)(self, sel_registerName("flashlightAvailabilityDidChange:"), YES);
	}
}

static void
hook_module_when_loaded(int tries)
{
	Class c = objc_getClass("CCUIFlashlightModuleViewController");

	if (c != Nil && fl_replace(c, "buttonTapped:forEvent:", (IMP)my_tapped, &orig_tapped)) {
		fl_replace(c, "flashlightAvailabilityDidChange:", (IMP)my_availability, &orig_availability);
		fl_replace(c, "viewWillAppear:", (IMP)my_will_appear, &orig_will_appear);
		fl_say("Control Center's flashlight button module taken in hand");
		return;
	}
	if (tries < 600) {
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * (int64_t)NSEC_PER_SEC), dispatch_get_main_queue(), ^{
			hook_module_when_loaded(tries + 1);
		});
	}
}

static bool
torch_on_this_boot(void)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;

	return sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && strstr(args, "torch=3") != NULL;
}

static void
take_controller(int tries)
{
	Class c = objc_getClass("SBUIFlashlightController");

	if (c == Nil) {
		if (tries < 30) {
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 1 * (int64_t)NSEC_PER_SEC), dispatch_get_main_queue(), ^{
				take_controller(tries + 1);
			});
		} else {
			fl_say("no SBUIFlashlightController class: Control Center's flashlight left as it is");
		}
		return;
	}
	fl_replace(c, "level", (IMP)my_level, &orig_level);
	fl_replace(c, "setLevel:", (IMP)my_set_level, &orig_set_level);
	fl_replace(c, "turnFlashlightOnForReason:", (IMP)my_on_for, &orig_on_for);
	fl_replace(c, "turnFlashlightOffForReason:", (IMP)my_off_for, &orig_off_for);
	fl_replace(c, "_turnPowerOff", (IMP)my_off_power, &orig_off_power);
	{
		IMP unused;

		fl_replace(c, "isAvailable", (IMP)my_available, &unused);
	}
	/* (the tweak waited 8 s after applicationDidFinishLaunching:; SpringBoard's main queue runs from about then) */
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 20 * (int64_t)NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		give_controller_a_flashlight();
	});
	hook_module_when_loaded(0);
	fl_say("built in (libhakios-sb): Control Center's and the lock screen's flashlight through AVFlashlight");
}

__attribute__((constructor))
static void
hakios_sb_flashlight_init(void)
{
	if (strcmp(getprogname(), "SpringBoard") != 0 || !torch_on_this_boot()) {
		return;
	}
	take_controller(0);
}
