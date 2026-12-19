/*
 * The volume slider on this phone's side, built into the system (2026-11-24): libhakios-volume.dylib, put into SpringBoard by
 * the kernel (etc/inject.conf). This phone's volume rocker is on the RIGHT edge; iOS 27 (this identity) draws its classic
 * volume slider on the LEFT. Here it is only moved: inside SBElasticVolumeViewController's full-size container, views on the
 * left half are mirrored to the right after each layout pass (the slider view's own setFrame:/setCenter: kept on the right
 * half), and the container is moved down by 25 points (the user: "position is good").
 *
 * It is the positioning part of the tweak Enable Volume Slider 2.7 (com.ioshyper.volumeslider, ~/port/tweaks27/
 * EnableVolumeSlider; whole, with its button pop-outs, backed up as EnableVolumeSlider-2.7-popouts). Left out at the user's
 * word: the pop-outs (iOS 27 has none) and the button-geometry answer (iOS 27 never asked it for this identity). The package
 * left the tweak list (tweaks-built-in: an installed com.ioshyper.volumeslider is removed at boot).
 * Optional: OffsetY in /var/mobile/Library/Preferences/com.ioshyper.volumeslider.plist (points, read once).
 * Lines on /dev/console: "hakios-volume: ...".
 */
#import <UIKit/UIKit.h>
#import <objc/runtime.h>
#include <fcntl.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>

static void
say(const char *format, ...)
{
	static int said;
	char line[300];
	int n = snprintf(line, sizeof(line), "hakios-volume: ");
	va_list ap;

	if (said++ > 40) {
		return;
	}
	va_start(ap, format);
	n += vsnprintf(line + n, sizeof(line) - (size_t)n, format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 2) n = sizeof(line) - 2;
	line[n++] = '\n';
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);
	if (fd >= 0) {
		write(fd, line, (size_t)n);
		close(fd);
	}
}

/* a method of `cls` itself replaced (added first when it is only inherited: the base class stays as it is) */
static BOOL
replace(Class cls, SEL sel, IMP mine, IMP *orig)
{
	Method m = cls != Nil ? class_getInstanceMethod(cls, sel) : NULL;

	if (m == NULL) {
		return NO;
	}
	*orig = method_getImplementation(m);
	if (!class_addMethod(cls, sel, mine, method_getTypeEncoding(m))) {
		method_setImplementation(class_getInstanceMethod(cls, sel), mine);
	}
	return YES;
}

static CGFloat offset_y = 25;

static IMP orig_did_layout, orig_set_frame, orig_set_center;

static void
my_did_layout(UIViewController *self, SEL cmd)
{
	static int told;

	((void (*)(id, SEL))orig_did_layout)(self, cmd);
	UIView *root = self.view;
	CGFloat W = root.bounds.size.width;

	for (UIView *container in root.subviews) {
		CGFloat CW = container.bounds.size.width;

		if (CW < W - 1) {
			continue;
		}
		CGRect cf = container.frame;
		if (cf.origin.y != offset_y) {
			cf.origin.y = offset_y;
			container.frame = cf;
		}
		for (UIView *s in container.subviews) {
			CGRect f = s.frame;

			if (f.size.width <= 0 || f.size.width >= CW - 1) {
				continue;
			}
			if (f.origin.x + f.size.width / 2 < CW / 2) {
				if (told++ < 4) {
					say("slider: %s at x %.0f (w %.0f) -> right side", object_getClassName(s), f.origin.x, f.size.width);
				}
				f.origin.x = CW - f.origin.x - f.size.width;
				s.frame = f;
			}
		}
	}
}

static void
my_set_frame(UIView *self, SEL cmd, CGRect f)
{
	CGFloat CW = self.superview.bounds.size.width;

	if (CW > 0 && f.size.width > 0 && f.size.width < CW - 1 && f.origin.x + f.size.width / 2 < CW / 2) {
		f.origin.x = CW - f.origin.x - f.size.width;
	}
	((void (*)(id, SEL, CGRect))orig_set_frame)(self, cmd, f);
}

static void
my_set_center(UIView *self, SEL cmd, CGPoint c)
{
	CGFloat CW = self.superview.bounds.size.width;

	if (CW > 0 && self.bounds.size.width < CW - 1 && c.x < CW / 2) {
		c.x = CW - c.x;
	}
	((void (*)(id, SEL, CGPoint))orig_set_center)(self, cmd, c);
}

__attribute__((constructor))
static void
hakios_volume_init(void)
{
	if (strcmp(getprogname(), "SpringBoard") != 0) {
		return;
	}
	NSDictionary *p = [NSDictionary dictionaryWithContentsOfFile:@"/var/mobile/Library/Preferences/com.ioshyper.volumeslider.plist"];
	id v = p[@"OffsetY"];
	if ([v respondsToSelector:@selector(doubleValue)]) {
		offset_y = (CGFloat)[v doubleValue];
	}

	Class vc = objc_getClass("SBElasticVolumeViewController");
	Class slider = objc_getClass("SBElasticSliderView") ?: objc_getClass("SBElasticSliderMaterialWrapperView");
	BOOL a = replace(vc, @selector(viewDidLayoutSubviews), (IMP)my_did_layout, &orig_did_layout);
	BOOL b = replace(slider, @selector(setFrame:), (IMP)my_set_frame, &orig_set_frame);
	BOOL c = replace(slider, @selector(setCenter:), (IMP)my_set_center, &orig_set_center);

	say("built in (libhakios-volume): the volume slider on the right, %.0f points down (layout %s, %s frame %s, center %s)",
	    offset_y, a ? "hooked" : "NOT THERE", slider != Nil ? class_getName(slider) : "no slider class", b ? "hooked" : "-",
	    c ? "hooked" : "-");
}
