/*
 * A wallpaper made from a photo is saved (libhakios-heicpng.dylib, put into PosterBoard and the Photos wallpaper maker
 * by the kernel: etc/inject.conf).
 *
 * Settings > Wallpaper > Add New Wallpaper > Photos: picking a photo led back to the picker, and nothing was saved. The
 * poster's images (the photo's proxy image, the new bitmaps of the poster's layers) are written as HEIC, and HEIC is
 * HEVC, for which this phone has no encoder: the write fails, and with it the poster. (The cause was found by iDroid,
 * github.com/tiann/iDroid, for its own port: the two writers, +[PFParallaxAssetResource saveImage:toURL:error:] and
 * PRSCodableImage, ask ImageIO for UTTypeHEIC.)
 *
 * Here an image destination for HEIC or HEIF made in these two programs is made for PNG instead. Whoever reads the
 * images back makes its image source without naming a type, so it reads the PNG; a file named .heic that holds a PNG is
 * read as one. PNG keeps every pixel, so nothing is lost, the files are only bigger.
 *
 * ImageIO's three ways to make a destination are interposed (dyld's __interpose section): with a URL, with a
 * CFMutableData, with a data consumer. Nothing else is changed. Lines on /dev/console: "hakios-heicpng: ...".
 */
#include <CoreFoundation/CoreFoundation.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct CGImageDestination *CGImageDestinationRef;
typedef struct CGDataConsumer *CGDataConsumerRef;

extern CGImageDestinationRef CGImageDestinationCreateWithURL(CFURLRef url, CFStringRef type, size_t count, CFDictionaryRef options);
extern CGImageDestinationRef CGImageDestinationCreateWithData(CFMutableDataRef data, CFStringRef type, size_t count, CFDictionaryRef options);
extern CGImageDestinationRef CGImageDestinationCreateWithDataConsumer(CGDataConsumerRef consumer, CFStringRef type, size_t count, CFDictionaryRef options);

static void
say(const char *format, ...)
{
	static int said;
	char line[240];
	int n = snprintf(line, sizeof(line), "hakios-heicpng: %s[%d]: ", getprogname(), getpid());
	va_list ap;

	if (said++ > 40) {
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

/* The type to make: PNG in place of HEIC or HEIF (an HEVC encoder's), any other as asked. */
static CFStringRef
writable(CFStringRef type, const char *how)
{
	if (type == NULL || CFGetTypeID(type) != CFStringGetTypeID()) {
		return type;
	}
	if (CFStringCompare(type, CFSTR("public.heic"), kCFCompareCaseInsensitive) == kCFCompareEqualTo ||
	    CFStringCompare(type, CFSTR("public.heif"), kCFCompareCaseInsensitive) == kCFCompareEqualTo) {
		say("an image %s was asked for as HEIC: made PNG (no HEVC encoder here)", how);
		return CFSTR("public.png");
	}
	return type;
}

static CGImageDestinationRef
my_CreateWithURL(CFURLRef url, CFStringRef type, size_t count, CFDictionaryRef options)
{
	return CGImageDestinationCreateWithURL(url, writable(type, "file"), count, options);
}

static CGImageDestinationRef
my_CreateWithData(CFMutableDataRef data, CFStringRef type, size_t count, CFDictionaryRef options)
{
	return CGImageDestinationCreateWithData(data, writable(type, "in memory"), count, options);
}

static CGImageDestinationRef
my_CreateWithDataConsumer(CGDataConsumerRef consumer, CFStringRef type, size_t count, CFDictionaryRef options)
{
	return CGImageDestinationCreateWithDataConsumer(consumer, writable(type, "stream"), count, options);
}

/* dyld's interposing: { replacement, replaced } */
__attribute__((used)) static const struct {
	const void *replacement;
	const void *replaced;
} interposers[] __attribute__((section("__DATA,__interpose"))) = {
	{ (const void *)my_CreateWithURL, (const void *)CGImageDestinationCreateWithURL },
	{ (const void *)my_CreateWithData, (const void *)CGImageDestinationCreateWithData },
	{ (const void *)my_CreateWithDataConsumer, (const void *)CGImageDestinationCreateWithDataConsumer },
};

__attribute__((constructor)) static void
start(void)
{
	say("loaded: HEIC images are written as PNG here");
}
