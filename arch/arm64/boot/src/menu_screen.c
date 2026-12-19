/* Part of the loader (included by loader.c, not compiled alone): the boot menu's screen, drawn into the framebuffer. */
/* ------------------------------------------------------------------------ */
/* Boot menu screen (popsicle 2026-12-12)                                   */

/*
 * The owner's own design (boot/Select3.png, boot/Boot.png, 12-12): "Choose Your Operating System", rows "Boot into
 * HyperOS" / "Boot into iOS" with a toggle each, then "Restart" / "Shut Down". The toggles follow the selection, one on
 * and one off, never both the same. The volume keys move the selection up and down, the power button confirms; then
 * Boot.png. The pictures are menu_images.h, made from the mockups on the PC by
 * work/ios-hyper/gen-menu-images.py (scaled to 1200 x 2608, 256 colours each). Only the toggles are drawn again on a
 * move. The loader's own text is kept off the screen from then on (screen_quiet); the log still fills.
 */
#include "menu_images.h"
#include "menu_art.h"

static int menu_bgr;            /* the framebuffer's byte order: 1 = blue first (GOP format 1), 0 = red first */

static uint32_t
menu_rgb(uint32_t rgb)
{
	uint32_t r = (rgb >> 16) & 0xff, g = (rgb >> 8) & 0xff, b = rgb & 0xff;

	return menu_bgr ? (r << 16 | g << 8 | b) : (b << 16 | g << 8 | r);
}

static int
menu_screen_usable(void)
{
	if (SCREEN.base == 0 || SCREEN.width < img_select.w || SCREEN.height < img_select.h || GOP == NULL ||
	    GOP->mode == NULL || GOP->mode->info == NULL) {
		return 0;
	}
	menu_bgr = GOP->mode->info->pixel_format == 1;
	return 1;
}

/* IMG with its top left corner at X0, Y0 */
static void
menu_image_at(const struct menu_image *img, uint32_t x0, uint32_t y0)
{
	uint32_t pal[256], at = 0;

	for (int k = 0; k < 256; k++) {
		pal[k] = menu_rgb(img->pal[k]);
	}
	for (uint32_t k = 0; k + 1 < img->n; k += 2) {
		uint32_t n = img->rle[k], px = pal[img->rle[k + 1]];

		for (uint32_t i = 0; i < n; i++, at++) {
			uint32_t x = x0 + at % img->w, y = y0 + at / img->w;

			if (x < SCREEN.width && y < SCREEN.height) {
				*(volatile uint32_t *)(uintptr_t)(SCREEN.base + (uint64_t)y * SCREEN.stride + x * 4ULL) = px;
			}
		}
	}
}

/* a full-screen picture, centred */
static void
menu_image_full(const struct menu_image *img)
{
	menu_image_at(img, (SCREEN.width - img->w) / 2, (SCREEN.height - img->h) / 2);
}

/*
 * (Select3.png, 12-12) the selection's look: the toggles show OS (0 iOS on, 1 HyperOS on, -1 both off: owner 12-12, while
 * Restart / Shut Down is selected), ACT 1 = the Restart row's checkmark, 2 = the Shut Down row's
 */
static void
menu_screen_select(int os, int act)
{
	uint32_t dx = (SCREEN.width - img_select.w) / 2, dy = (SCREEN.height - img_select.h) / 2;

	if (!menu_screen_usable()) {
		return;
	}
	menu_image_at(os == 1 ? &img_toggle_on : &img_toggle_off, dx + MENU_TOGGLE_X, dy + MENU_TOGGLE_Y_HYPEROS);
	menu_image_at(os == 0 ? &img_toggle_on : &img_toggle_off, dx + MENU_TOGGLE_X, dy + MENU_TOGGLE_Y_IOS);
	menu_image_at(act == 1 ? &img_restart_sel : &img_restart, dx, dy + MENU_RESTART_Y);
	menu_image_at(act == 2 ? &img_shutdown_sel : &img_shutdown, dx, dy + MENU_SHUTDOWN_Y);
}

/* the whole menu (see menu_screen_select). 0: no screen to draw on */
static int
menu_screen_choice(int os, int act)
{
	if (!menu_screen_usable()) {
		return 0;
	}
	screen_quiet = 1;
	menu_image_full(&img_select);
	menu_screen_select(os, act);
	return 1;
}

/* a black screen (Shut Down) */
/*
 * (2026-12-14, owner: "can it also turn off the rear display at the same time as the front one") the rear screen (596 x 976,
 * DSI 1) shows the picture the bootloader left right after the main screen's in Mu's Display_Reserved, its pipe re-reading
 * it every frame (drivers/board/rear.c: 0xfd3f0400, stride 2384). Black there is the OLED's pixels off, as on the front.
 * Only when the main screen's picture ends exactly where the rear's begins (the layout rear.c was written from); the
 * picture is kept, and put back for the menu.
 */
#define REAR_PICTURE            0xfd3f0400ULL
#define REAR_PICTURE_BYTES      (2384ULL * 976)

static uint32_t *rear_kept;

static int
rear_picture_here(void)
{
	return SCREEN.base != 0 && SCREEN.base + (uint64_t)SCREEN.height * SCREEN.stride == REAR_PICTURE;
}

static void
menu_rear_black(void)
{
	volatile uint32_t *rear = (volatile uint32_t *)(uintptr_t)REAR_PICTURE;

	if (!rear_picture_here()) {
		print("ios-hyper: the rear screen's picture is not where it was: left as it is\n");
		return;
	}
	if (rear_kept == NULL && EFI_ERROR(BS->allocate_pool(4 /* EfiBootServicesData */, REAR_PICTURE_BYTES, (void **)&rear_kept))) {
		rear_kept = NULL;
	}
	for (uint64_t i = 0; i < REAR_PICTURE_BYTES / 4; i++) {
		if (rear_kept != NULL) {
			rear_kept[i] = rear[i];
		}
		rear[i] = 0;
	}
}

static void
menu_rear_back(void)
{
	volatile uint32_t *rear = (volatile uint32_t *)(uintptr_t)REAR_PICTURE;

	if (rear_kept == NULL || !rear_picture_here()) {
		return;
	}
	for (uint64_t i = 0; i < REAR_PICTURE_BYTES / 4; i++) {
		rear[i] = rear_kept[i];
	}
}

static void
menu_screen_black(void)
{
	if (!menu_screen_usable()) {
		return;
	}
	menu_rear_black();
	screen_quiet = 1;
	for (uint32_t y = 0; y < SCREEN.height; y++) {
		for (uint32_t x = 0; x < SCREEN.width; x++) {
			*(volatile uint32_t *)(uintptr_t)(SCREEN.base + (uint64_t)y * SCREEN.stride + x * 4ULL) = 0;
		}
	}
}

/* after Continue: the owner's Boot.png */
static void
menu_screen_boot(void)
{
	if (menu_screen_usable()) {
		screen_quiet = 1;
		menu_image_full(&img_boot);
	}
}

/* one line of text on a black screen (no iOS bundle) */
static void
menu_screen_line(const struct menu_art *art)
{
	uint32_t x0, y0, at = 0, white = 0;

	if (!menu_screen_usable()) {
		return;
	}
	screen_quiet = 1;
	for (uint32_t y = 0; y < SCREEN.height; y++) {
		for (uint32_t x = 0; x < SCREEN.width; x++) {
			*(volatile uint32_t *)(uintptr_t)(SCREEN.base + (uint64_t)y * SCREEN.stride + x * 4ULL) = 0;
		}
	}
	x0 = (SCREEN.width - art->w) / 2;
	y0 = (SCREEN.height - art->h) / 2;
	for (uint32_t k = 0; k + 1 < art->n; k += 2) {
		unsigned n = art->rle[k], a = art->rle[k + 1];

		white = a << 16 | a << 8 | a;
		for (unsigned i = 0; i < n; i++, at++) {
			if (a != 0) {
				*(volatile uint32_t *)(uintptr_t)(SCREEN.base + (uint64_t)(y0 + at / art->w) * SCREEN.stride +
				    (x0 + at % art->w) * 4ULL) = white;
			}
		}
	}
}
