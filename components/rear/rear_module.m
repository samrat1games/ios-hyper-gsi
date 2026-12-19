/*
 * (rear-fix, 2026-11-24) lines on /dev/console ("rear-cc: tap: ...", a refused sysctl write said); a slider drag that wakes
 * the screen writes power AND brightness in one go. The panel not following the commands is the kernel's (rear.c).
 *
 * (iOS 27 port, draft 2026-11-24) components/rear/rear_module.m -> /hakios/lib/RearDisplayModule.bundle (root26-darwin.sh),
 * placed by mkimage26.py at /System/Library/ControlCenter/Bundles/RearDisplayModule.bundle with its id appended to
 * ControlCenterServices.framework/ModuleAllowedList.plist. Code unchanged from 16.5: every class / method / function it uses is
 * in iOS 27's ControlCenterUIKit (work/syms27.txt: CCUIButtonModuleViewController setGlyphImage/setSelectedGlyphImage/
 * setSelectedGlyphColor/setSelected/buttonView/buttonTapped:forEvent:/will+didTransitionToExpandedContentMode:,
 * CCUIContinuousSliderView initWithFrame:, CCUIBaseSliderView setValue/setGlyphVisible, CCUISliderModuleBackgroundViewController,
 * CCUISliderExpandedContentModuleHeight/Width, CCUISliderExpandedModuleContinuousCornerRadius). -setContinuousSliderCornerRadius:
 * is not listed on 27: already behind respondsToSelector. components/rear/sb_rear.c (in libhakios-sb.dylib) puts the button
 * among the controls once.
 *
 * Rear Display (2026-11-16, user): a Control Center button for the rear screen, built the way Apple's Flashlight is.
 *   tap        the rear screen on / off (kern.hakios.rear_power, bsd/dev/hakios.dsi.c; reard stops painting while it is off)
 *   hold       the big slider, as the screen brightness one (CCUIContinuousSliderView): the rear screen's brightness, live
 *              (kern.hakios.rear_brightness, 8..4095, on a squared curve as the main panel's)
 * Both are kept in /var/mobile/Library/Preferences/com.ioshyper.rear.plist (power, brightness 0..1), which reard reads when it
 * starts and the package keeper keeps on the computer with the other settings.
 * The glyph: the back of the phone -- its outline, and the camera island across the top with the cameras on its left and the
 * small screen to their right.
 * A bundle in the system image's /System/Library/ControlCenter/Bundles (build.sh), its identifier added to
 * ControlCenterServices' ModuleAllowedList.plist; inject_sb.c adds it to the controls shown.
 */
#import <UIKit/UIKit.h>
#include <objc/message.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define PREFS @"/var/mobile/Library/Preferences/com.ioshyper.rear.plist"

@protocol CCUIContentModuleContentViewController <NSObject>
@end
@protocol CCUIContentModule <NSObject>
@end

@interface CCUIButtonModuleView : UIControl
@end

@interface CCUIButtonModuleViewController : UIViewController <CCUIContentModuleContentViewController>
@property (retain, nonatomic) UIImage *glyphImage;
@property (retain, nonatomic) UIColor *glyphColor;
@property (retain, nonatomic) UIImage *selectedGlyphImage;
@property (retain, nonatomic) UIColor *selectedGlyphColor;
@property (nonatomic, getter=isSelected) BOOL selected;
@property (nonatomic, getter=isExpanded) BOOL expanded;
@property (readonly, nonatomic) CCUIButtonModuleView *buttonView;
- (void)buttonTapped:(id)sender forEvent:(UIEvent *)event;
- (void)willTransitionToExpandedContentMode:(BOOL)expanded;
- (void)didTransitionToExpandedContentMode:(BOOL)expanded;
@end

@interface CCUIBaseSliderView : UIControl
@property (nonatomic) float value;
@property (retain, nonatomic) UIImage *glyphImage;
@property (nonatomic, getter=isGlyphVisible) BOOL glyphVisible;
@end

@interface CCUIContinuousSliderView : CCUIBaseSliderView
@property (nonatomic) double continuousSliderCornerRadius;
@property (nonatomic) unsigned long long axis;
@end

@interface CCUISliderModuleBackgroundViewController : UIViewController
- (void)setHeaderGlyphImage:(UIImage *)image;
@end

extern CGFloat CCUISliderExpandedContentModuleHeight(void);
extern CGFloat CCUISliderExpandedContentModuleWidth(void);
extern CGFloat CCUISliderExpandedModuleContinuousCornerRadius(void);

static int
sysctl_get(const char *name, int fallback)
{
	int v = fallback;
	size_t n = sizeof(v);

	return sysctlbyname(name, &v, &n, NULL, 0) == 0 ? v : fallback;
}

/* (2026-11-24, rear-fix) a line on /dev/console, "rear-cc: ...", as sb_rear.c writes them */
static void
cc_say(NSString *line)
{
	NSData *d = [[NSString stringWithFormat:@"rear-cc: %@\n", line] dataUsingEncoding:NSUTF8StringEncoding];
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_NONBLOCK);

	if (fd >= 0) {
		write(fd, d.bytes, d.length);
		close(fd);
	}
}

/*
 * (2026-11-24, rear-fix) the write said when it fails: the 11-24 21:05 log shows the taps reaching the kernel (its "DCS 0x28
 * (display off) sent" comes BEFORE reard's "its settings changed" line, which only follows the file a second later), so a
 * failure here would be news -- e.g. a sandbox that forbids sysctl writes if the module is ever hosted outside SpringBoard.
 */
static void
sysctl_set(const char *name, int v)
{
	if (sysctlbyname(name, NULL, NULL, &v, sizeof(v)) != 0) {
		cc_say([NSString stringWithFormat:@"%s = %d refused: %s (reard follows the settings file instead)", name, v,
		    strerror(errno)]);
	}
}

static NSMutableDictionary *
prefs(void)
{
	NSMutableDictionary *d = [NSMutableDictionary dictionaryWithContentsOfFile:PREFS];
	return d ?: [NSMutableDictionary dictionary];
}

static void
prefs_set(NSString *key, id value)
{
	NSMutableDictionary *d = prefs();
	d[key] = value;
	[d writeToFile:PREFS atomically:YES];
}

/* the slider's 0..1 and the panel's 8..4095, squared (the default 0x300 is about 0.43) */
static int level_for(float v) { return 8 + (int)lroundf(4087.0f * v * v); }
static float value_for(int level) { return level <= 8 ? 0 : sqrtf((float)(level - 8) / 4087.0f); }

static UIImage *
rear_glyph(void)
{
	UIGraphicsImageRendererFormat *format = [UIGraphicsImageRendererFormat preferredFormat];
	/* (18:40, user: 5% bigger, the Flashlight's size; 19:10: another 10%) everything drawn 1.05 x 1.1 times as large, on a
	   canvas grown to match */
	const CGFloat grow = 1.05 * 1.10;
	UIGraphicsImageRenderer *r = [[UIGraphicsImageRenderer alloc] initWithSize:CGSizeMake(30 * grow, 30 * grow) format:format];
	UIImage *image = [r imageWithActions:^(UIGraphicsImageRendererContext *c) {
		CGContextScaleCTM(c.CGContext, grow, grow);
		CGRect body = CGRectMake(7.5, 1.5, 15, 27);
		UIBezierPath *outline = [UIBezierPath bezierPathWithRoundedRect:body cornerRadius:3.5];
		outline.lineWidth = 2;
		[[UIColor blackColor] set];
		[outline stroke];
		/* the island across the top, the cameras on its left (cut out), the screen on the right */
		CGRect island = CGRectMake(10, 4, 10, 7.5);
		[[UIBezierPath bezierPathWithRoundedRect:island cornerRadius:2] fill];
		CGContextSetBlendMode(c.CGContext, kCGBlendModeClear);
		[[UIBezierPath bezierPathWithOvalInRect:CGRectMake(11, 5, 2.6, 2.6)] fill];
		[[UIBezierPath bezierPathWithOvalInRect:CGRectMake(11, 8, 2.6, 2.6)] fill];
		[[UIBezierPath bezierPathWithRect:CGRectMake(14.6, 4, 0.9, 7.5)] fill];
	}];
	return [image imageWithRenderingMode:UIImageRenderingModeAlwaysTemplate];
}

@interface HKRearViewController : CCUIButtonModuleViewController
@end

@implementation HKRearViewController {
	CCUIContinuousSliderView *_slider;
}

- (void)viewDidLoad
{
	[super viewDidLoad];
	UIImage *glyph = rear_glyph();
	self.glyphImage = glyph;
	self.selectedGlyphImage = glyph;
	/* (user, 18:00: on, the white glyph vanished on the white button) coloured when on -- (19:10) green, not blue */
	self.selectedGlyphColor = [UIColor systemGreenColor];

	_slider = [[CCUIContinuousSliderView alloc] initWithFrame:self.view.bounds];
	/* (user, 18:20: the big brightness slider has no glyph in it -- the sun is ABOVE it) the sun is the background view
	   controller's header now (HKRearModule), none in the slider */
	_slider.glyphVisible = NO;
	_slider.alpha = 0;
	_slider.userInteractionEnabled = NO;
	[_slider addTarget:self action:@selector(sliderChanged:) forControlEvents:UIControlEventValueChanged];
	[self.view addSubview:_slider];
}

- (void)viewWillAppear:(BOOL)animated
{
	[super viewWillAppear:animated];
	self.selected = sysctl_get("kern.hakios.rear_power", 0) != 0;
	_slider.value = value_for(sysctl_get("kern.hakios.rear_brightness", 0x300));
}

- (void)viewWillLayoutSubviews
{
	[super viewWillLayoutSubviews];
	_slider.frame = self.view.bounds;
	if ([_slider respondsToSelector:@selector(setContinuousSliderCornerRadius:)]) {
		_slider.continuousSliderCornerRadius = CCUISliderExpandedModuleContinuousCornerRadius();
	}
}

- (void)show:(BOOL)expanded
{
	_slider.alpha = expanded ? 1 : 0;
	_slider.userInteractionEnabled = expanded;
	self.buttonView.alpha = expanded ? 0 : 1;
	self.buttonView.userInteractionEnabled = !expanded;
}

- (BOOL)shouldBeginTransitionToExpandedContentModule { return YES; }
- (BOOL)_canShowWhileLocked { return YES; }
- (double)preferredExpandedContentHeight { return CCUISliderExpandedContentModuleHeight(); }
- (double)preferredExpandedContentWidth { return CCUISliderExpandedContentModuleWidth(); }
- (double)preferredExpandedContinuousCornerRadius { return CCUISliderExpandedModuleContinuousCornerRadius(); }

- (void)willTransitionToExpandedContentMode:(BOOL)expanded
{
	[super willTransitionToExpandedContentMode:expanded];
	if (expanded) {
		_slider.value = value_for(sysctl_get("kern.hakios.rear_brightness", 0x300));
	}
	[UIView animateWithDuration:0.25 animations:^{ [self show:expanded]; }];
}

- (void)didTransitionToExpandedContentMode:(BOOL)expanded
{
	[super didTransitionToExpandedContentMode:expanded];
	[self show:expanded];
}

- (void)buttonTapped:(id)sender forEvent:(UIEvent *)event
{
	BOOL on = sysctl_get("kern.hakios.rear_power", 0) == 0;

	sysctl_set("kern.hakios.rear_power", on);
	self.selected = on;
	prefs_set(@"power", @(on));
	cc_say([NSString stringWithFormat:@"tap: the rear screen %s (kern.hakios.rear_power now %d)", on ? "on" : "off",
	    sysctl_get("kern.hakios.rear_power", -1)]);
}

- (void)sliderChanged:(CCUIContinuousSliderView *)slider
{
	int level = level_for(slider.value);

	sysctl_set("kern.hakios.rear_brightness", level);
	/* a brightness chosen with the screen off turns it on: the change is to be seen. (rear-fix) the brightness goes into
	   the file in the same write as the power, so that file and kernel never disagree while the finger moves */
	if (sysctl_get("kern.hakios.rear_power", 0) == 0) {
		sysctl_set("kern.hakios.rear_power", 1);
		self.selected = YES;
		NSMutableDictionary *d = prefs();
		d[@"power"] = @YES;
		d[@"brightness"] = @(slider.value);
		[d writeToFile:PREFS atomically:YES];
	}
	/* kept once the finger has rested half a second, not at every step of the drag */
	static int generation;
	int mine = ++generation;
	float value = slider.value;
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC / 2), dispatch_get_main_queue(), ^{
		if (mine == generation) {
			prefs_set(@"brightness", @(value));
		}
	});
}
@end

/* (18:40, the user: no sun above the slider) the Flashlight's background sets its header glyph in -viewWillAppear: (through
   _updateGlyphForFlashlightLevel:), once its view is there -- set before, as 1.0 did, it is lost */
@interface HKRearBackgroundViewController : CCUISliderModuleBackgroundViewController
@end

/* (19:10, user: the sun has a shadow, it should not) not Control Center's header glyph (its visual styling draws it twice
   here): a plain white image view of ours, where the header goes (-_headerCenterForBounds:, the class's own placement) */
@implementation HKRearBackgroundViewController {
	UIImageView *_sun;
}

- (void)viewDidLoad
{
	[super viewDidLoad];
	UIImageSymbolConfiguration *size = [UIImageSymbolConfiguration configurationWithPointSize:30 weight:UIImageSymbolWeightRegular];
	_sun = [[UIImageView alloc] initWithImage:[UIImage systemImageNamed:@"sun.max.fill" withConfiguration:size]];
	_sun.tintColor = [UIColor whiteColor];
	_sun.layer.shadowOpacity = 0;
	[self.view addSubview:_sun];
}

- (void)viewDidLayoutSubviews
{
	[super viewDidLayoutSubviews];
	/* (19:15: -_headerCenterForBounds: answered y = NaN without a header glyph of its own, and SpringBoard aborted on
	   "CALayer position contains NaN" when the slider opened) placed here: the middle of the room above the slider, which
	   sits in the middle of the expanded view */
	CGRect bounds = self.view.bounds;
	CGFloat above = (bounds.size.height - CCUISliderExpandedContentModuleHeight()) / 2;
	CGPoint at = CGPointMake(CGRectGetMidX(bounds), above / 2);
	if (!isfinite(at.x) || !isfinite(at.y) || above < 40) {
		at = CGPointMake(isfinite(CGRectGetMidX(bounds)) ? CGRectGetMidX(bounds) : 0, 60);
	}
	_sun.center = at;
}
@end

@interface HKRearModule : NSObject <CCUIContentModule>
@end

@implementation HKRearModule {
	HKRearViewController *_controller;
	HKRearBackgroundViewController *_background;
}

- (UIViewController *)contentViewController
{
	if (_controller == nil) {
		_controller = [[HKRearViewController alloc] initWithNibName:nil bundle:nil];
	}
	return _controller;
}

/* the expanded module's surroundings, as the Flashlight's and the screen brightness': the sun above the slider */
- (UIViewController *)backgroundViewController
{
	if (_background == nil) {
		_background = [[HKRearBackgroundViewController alloc] initWithNibName:nil bundle:nil];
	}
	return _background;
}
@end
