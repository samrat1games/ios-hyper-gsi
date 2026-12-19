/*
 * Host tests of Choicy's rules in the tweak loader (components/tweaks/choicy.h, the file itself included): sample
 * com.opa334.choicyprefs.plist files, as Choicy's settings pane writes them, read by a small XML property list reader
 * of this file's into just enough of CoreFoundation (this file's too), and what the loader then opens in an
 * application, an extension, a daemon, with and without Choicy's environment variables.
 */
#define _GNU_SOURCE
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures, checks;

#define CHECK(cond, ...) do { \
	checks++; \
	if (!(cond)) { \
		failures++; \
		printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
		printf(__VA_ARGS__); \
		printf("\n"); \
	} \
} while (0)

/* ---- CoreFoundation: dictionaries, arrays, strings, numbers, booleans ------------------------------------ */

typedef unsigned char Boolean;
typedef long CFIndex;
typedef unsigned long CFTypeID;
typedef uint32_t CFStringEncoding;
typedef const void *CFTypeRef, *CFAllocatorRef, *CFStringRef;
typedef enum { kCFNumberLongLongType = 11 } CFNumberType;
#define kCFStringEncodingUTF8   0x08000100

enum { T_DICT = 1, T_ARRAY, T_STRING, T_NUMBER, T_BOOLEAN };
struct obj {
	CFTypeID type;
	char *string;                   /* a string's; a dictionary's keys are strings among items, every other one */
	long long number;               /* a number's, a boolean's */
	int n;
	struct obj **items;
	bool made;                      /* by CFStringCreateWithCString: CFRelease frees it */
};

static CFTypeID CFDictionaryGetTypeID(void) { return T_DICT; }
static CFTypeID CFArrayGetTypeID(void) { return T_ARRAY; }
static CFTypeID CFStringGetTypeID(void) { return T_STRING; }
static CFTypeID CFNumberGetTypeID(void) { return T_NUMBER; }
static CFTypeID CFBooleanGetTypeID(void) { return T_BOOLEAN; }
static CFTypeID CFGetTypeID(CFTypeRef o) { return ((const struct obj *)o)->type; }
static Boolean CFBooleanGetValue(CFTypeRef o) { return ((const struct obj *)o)->number != 0; }
static CFIndex CFArrayGetCount(CFTypeRef o) { return ((const struct obj *)o)->n; }
static CFTypeRef CFArrayGetValueAtIndex(CFTypeRef o, CFIndex i) { return ((const struct obj *)o)->items[i]; }

static Boolean
CFNumberGetValue(CFTypeRef o, CFNumberType type, void *out)
{
	(void)type;
	*(long long *)out = ((const struct obj *)o)->number;
	return true;
}

static Boolean
CFStringGetCString(CFTypeRef o, char *out, CFIndex size, CFStringEncoding encoding)
{
	const struct obj *s = o;

	(void)encoding;
	if ((CFIndex)strlen(s->string) >= size) {
		return false;
	}
	strcpy(out, s->string);
	return true;
}

static CFStringRef
CFStringCreateWithCString(CFAllocatorRef allocator, const char *text, CFStringEncoding encoding)
{
	struct obj *s = calloc(1, sizeof(*s));

	(void)allocator, (void)encoding;
	s->type = T_STRING;
	s->string = strdup(text);
	s->made = true;
	return s;
}

static void
CFRelease(CFTypeRef o)
{
	struct obj *s = (struct obj *)o;

	if (s->made) {
		free(s->string);
		free(s);
	}
}

static CFTypeRef
CFDictionaryGetValue(CFTypeRef o, CFTypeRef key)
{
	const struct obj *d = o;

	for (int i = 0; i + 1 < d->n; i += 2) {
		if (strcmp(d->items[i]->string, ((const struct obj *)key)->string) == 0) {
			return d->items[i + 1];
		}
	}
	return NULL;
}

#include "../components/tweaks/choicy.h"

/* ---- an XML property list, as plutil -convert xml1 writes one ------------------------------------------- */

static const char *at;

static void
skip_blanks(void)
{
	while (*at == ' ' || *at == '\t' || *at == '\n' || *at == '\r') {
		at++;
	}
}

static char *
text_until(const char *end)
{
	const char *stop = strstr(at, end);
	char *text = strndup(at, (size_t)(stop - at));

	at = stop + strlen(end);
	return text;
}

static struct obj *
parse(void)
{
	struct obj *o = calloc(1, sizeof(*o));

	skip_blanks();
	if (strncmp(at, "<array/>", 8) == 0 || strncmp(at, "<dict/>", 7) == 0) {
		o->type = at[1] == 'a' ? T_ARRAY : T_DICT;
		at += o->type == T_ARRAY ? 8 : 7;
	} else if (strncmp(at, "<dict>", 6) == 0 || strncmp(at, "<array>", 7) == 0) {
		bool dict = at[1] == 'd';

		o->type = dict ? T_DICT : T_ARRAY;
		at += dict ? 6 : 7;
		for (;;) {
			skip_blanks();
			if (strncmp(at, dict ? "</dict>" : "</array>", dict ? 7 : 8) == 0) {
				at += dict ? 7 : 8;
				break;
			}
			o->items = realloc(o->items, sizeof(*o->items) * (size_t)(o->n + 2));
			if (dict) {
				struct obj *key = calloc(1, sizeof(*key));

				at += strlen("<key>");
				key->type = T_STRING;
				key->string = text_until("</key>");
				o->items[o->n++] = key;
			}
			o->items[o->n++] = parse();
		}
	} else if (strncmp(at, "<string>", 8) == 0) {
		at += 8;
		o->type = T_STRING;
		o->string = text_until("</string>");
	} else if (strncmp(at, "<integer>", 9) == 0) {
		char *text;

		at += 9;
		text = text_until("</integer>");
		o->type = T_NUMBER;
		o->number = atoll(text);
		free(text);
	} else if (strncmp(at, "<true/>", 7) == 0 || strncmp(at, "<false/>", 8) == 0) {
		o->type = T_BOOLEAN;
		o->number = at[1] == 't';
		at += o->number ? 7 : 8;
	} else {
		printf("FAIL: the sample plist at \"%.20s\"\n", at);
		exit(1);
	}
	return o;
}

static void
free_obj(struct obj *o)
{
	for (int i = 0; i < o->n; i++) {
		free_obj(o->items[i]);
	}
	free(o->items);
	free(o->string);
	free(o);
}

static struct obj *
read_plist(const char *xml)
{
	at = strstr(xml, "<plist version=\"1.0\">");
	at += strlen("<plist version=\"1.0\">");
	return parse();
}

#define PLIST(body) \
	"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n" \
	"<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n" \
	"<plist version=\"1.0\">\n" body "\n</plist>\n"

/* ---- the samples ------------------------------------------------------------------------------------------- */

/* as Choicy 1.5's settings pane writes them: per application, per daemon, and a global deny list */
static const char sample[] = PLIST(
"<dict>\n"
"	<key>appSettings</key>\n"
"	<dict>\n"
"		<key>com.example.game</key>\n"
"		<dict>\n"
"			<key>tweakInjectionDisabled</key>\n"
"			<true/>\n"
"		</dict>\n"
"		<key>com.example.allow</key>\n"
"		<dict>\n"
"			<key>customTweakConfigurationEnabled</key>\n"
"			<true/>\n"
"			<key>allowedTweaks</key>\n"
"			<array>\n"
"				<string>Alpha</string>\n"
"				<string>Global</string>\n"
"			</array>\n"
"			<key>deniedTweaks</key>\n"
"			<array>\n"
"				<string>Alpha</string>\n"
"			</array>\n"
"		</dict>\n"
"		<key>com.example.deny</key>\n"
"		<dict>\n"
"			<key>customTweakConfigurationEnabled</key>\n"
"			<true/>\n"
"			<key>allowDenyMode</key>\n"
"			<integer>2</integer>\n"
"			<key>deniedTweaks</key>\n"
"			<array>\n"
"				<string>Beta</string>\n"
"			</array>\n"
"			<key>overwriteGlobalTweakConfiguration</key>\n"
"			<true/>\n"
"		</dict>\n"
"		<key>com.example.emptyallow</key>\n"
"		<dict>\n"
"			<key>customTweakConfigurationEnabled</key>\n"
"			<true/>\n"
"			<key>allowDenyMode</key>\n"
"			<integer>1</integer>\n"
"			<key>allowedTweaks</key>\n"
"			<array/>\n"
"		</dict>\n"
"		<key>com.example.off</key>\n"
"		<dict>\n"
"			<key>customTweakConfigurationEnabled</key>\n"
"			<false/>\n"
"			<key>allowedTweaks</key>\n"
"			<array>\n"
"				<string>Alpha</string>\n"
"			</array>\n"
"		</dict>\n"
"		<key>com.example.widget</key>\n"
"		<dict>\n"
"			<key>tweakInjectionDisabled</key>\n"
"			<true/>\n"
"		</dict>\n"
"		<key>com.apple.Preferences</key>\n"
"		<dict>\n"
"			<key>tweakInjectionDisabled</key>\n"
"			<true/>\n"
"		</dict>\n"
"		<key>com.apple.springboard</key>\n"
"		<dict>\n"
"			<key>tweakInjectionDisabled</key>\n"
"			<true/>\n"
"		</dict>\n"
"		<key>backboardd</key>\n"
"		<dict>\n"
"			<key>tweakInjectionDisabled</key>\n"
"			<true/>\n"
"		</dict>\n"
"	</dict>\n"
"	<key>daemonSettings</key>\n"
"	<dict>\n"
"		<key>backboardd</key>\n"
"		<dict>\n"
"			<key>customTweakConfigurationEnabled</key>\n"
"			<true/>\n"
"			<key>allowDenyMode</key>\n"
"			<integer>2</integer>\n"
"			<key>deniedTweaks</key>\n"
"			<array>\n"
"				<string>Beta</string>\n"
"			</array>\n"
"		</dict>\n"
"		<key>com.example.game</key>\n"
"		<dict>\n"
"			<key>tweakInjectionDisabled</key>\n"
"			<true/>\n"
"		</dict>\n"
"	</dict>\n"
"	<key>globalDeniedTweaks</key>\n"
"	<array>\n"
"		<string>Global</string>\n"
"	</array>\n"
"	<key>preferenceVersion</key>\n"
"	<integer>2</integer>\n"
"</dict>");

/* ---- what the loader opens --------------------------------------------------------------------------------- */

/*
 * The tweaks a process opens, under its rules: "   Choicy" (Choicy's own), Alpha, Beta, Global (tweaks), Plain (a list
 * with no Filter: not a tweak, as Choicy sees it), PreferenceLoader, ChoicySB. A string of the names opened, by ","
 */
static const char *const names[] = { "   Choicy", "Alpha", "Beta", "ChoicySB", "Global", "Plain", "PreferenceLoader" };

static const char *
opened(const char *exe_path, const char *bundle, struct obj *prefs)
{
	static char out[256];
	struct choicy c;

	choicy_load(&c, exe_path, bundle, prefs);
	out[0] = 0;
	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		const char *why;

		if (choicy_allows(&c, names[i], strcmp(names[i], "Plain") != 0, &why)) {
			snprintf(out + strlen(out), sizeof(out) - strlen(out), "%s%s", out[0] ? "," : "", names[i]);
		} else {
			CHECK(why != NULL && why[0] != 0, "%s refused with no reason", names[i]);
		}
	}
	choicy_free(&c);
	return out;
}

#define EXPECT(exe, bundle, prefs, want) do { \
	const char *got = opened((exe), (bundle), (prefs)); \
	CHECK(strcmp(got, (want)) == 0, "%s: opened \"%s\", expected \"%s\"", (exe), got, (want)); \
} while (0)

#define ALL                     "   Choicy,Alpha,Beta,ChoicySB,Global,Plain,PreferenceLoader"
#define ALL_BUT_GLOBAL          "   Choicy,Alpha,Beta,ChoicySB,Plain,PreferenceLoader"

int
main(void)
{
	struct obj *prefs = read_plist(sample);

	unsetenv("CHOICY_DENIED_TWEAKS_OVERRIDE");
	unsetenv("CHOICY_ALLOWED_TWEAKS_OVERRIDE");
	unsetenv("CHOICY_OVERWRITE_GLOBAL_TWEAK_CONFIGURATION_OVERRIDE");
	unsetenv("_ChoicyInjectionEnabledFromSpringBoard");

	/* how a process is told: by the directory its executable is in */
	CHECK(choicy_process_type("/var/containers/Bundle/Application/X/Game.app/Game") == CHOICY_APP, "app");
	CHECK(choicy_process_type("/private/var/containers/Bundle/Application/X/Game.app/PlugIns/W.appex/W") == CHOICY_PLUGIN, "appex");
	CHECK(choicy_process_type("/usr/libexec/backboardd") == CHOICY_BINARY, "daemon");
	CHECK(choicy_process_type("/x.app") == CHOICY_BINARY, "a file named .app at /");
	CHECK(choicy_process_type("Game") == CHOICY_BINARY, "no directory");

	/* no preferences: everything (only the environment could say otherwise) */
	EXPECT("/Applications/Game.app/Game", "com.example.game", NULL, ALL);
	/* an application Choicy has nothing on: all but the globally denied */
	EXPECT("/Applications/Other.app/Other", "com.example.other", prefs, ALL_BUT_GLOBAL);

	/* tweak injection disabled: none of the tweaks; Choicy itself and a list with no Filter still */
	EXPECT("/var/containers/Bundle/Application/X/Game.app/Game", "com.example.game", prefs, "   Choicy,Plain");
	/* ... unless launched "with tweaks" from SpringBoard (the global list holds still) */
	setenv("_ChoicyInjectionEnabledFromSpringBoard", "1", 1);
	EXPECT("/var/containers/Bundle/Application/X/Game.app/Game", "com.example.game", prefs, ALL_BUT_GLOBAL);
	unsetenv("_ChoicyInjectionEnabledFromSpringBoard");

	/* allow mode (allowDenyMode absent: 1): the allow list only, the deny list not looked at, the global list on top */
	EXPECT("/Applications/A.app/A", "com.example.allow", prefs, "   Choicy,Alpha,Plain");
	/* deny mode, global configuration overwritten: all but Beta, Global too */
	EXPECT("/Applications/D.app/D", "com.example.deny", prefs, "   Choicy,Alpha,ChoicySB,Global,Plain,PreferenceLoader");
	/* an empty allow list: no tweak */
	EXPECT("/Applications/E.app/E", "com.example.emptyallow", prefs, "   Choicy,Plain");
	/* custom configuration off: its lists are not looked at */
	EXPECT("/Applications/O.app/O", "com.example.off", prefs, ALL_BUT_GLOBAL);

	/* an extension: by its bundle identifier, in appSettings */
	EXPECT("/Applications/W.app/PlugIns/W.appex/W", "com.example.widget", prefs, "   Choicy,Plain");

	/* a daemon: by its file name in daemonSettings, never appSettings (which has a "backboardd" too) */
	EXPECT("/usr/libexec/backboardd", NULL, prefs, "   Choicy,Alpha,ChoicySB,Plain,PreferenceLoader");
	/* a daemon's bundle identifier is not used (Choicy takes one for .app and .appex only) */
	EXPECT("/usr/libexec/gamed", "com.example.game", prefs, ALL_BUT_GLOBAL);
	/* a name in daemonSettings that is a bundle identifier, for an executable of that name */
	EXPECT("/usr/libexec/com.example.game", NULL, prefs, "   Choicy,Plain");

	/* what Choicy keeps where it needs it: PreferenceLoader in Settings, ChoicySB in SpringBoard */
	EXPECT("/Applications/Preferences.app/Preferences", "com.apple.Preferences", prefs, "   Choicy,Plain,PreferenceLoader");
	EXPECT("/System/Library/CoreServices/SpringBoard.app/SpringBoard", "com.apple.springboard", prefs, "   Choicy,ChoicySB,Plain");
	/* (only in those: ChoicySB in an application with injection disabled is refused) */
	EXPECT("/Applications/Game.app/Game", "com.example.game", prefs, "   Choicy,Plain");

	/* names are matched exactly */
	{
		struct choicy c;
		const char *why;

		choicy_load(&c, "/Applications/A.app/A", "com.example.allow", prefs);
		CHECK(!choicy_allows(&c, "alpha", true, &why), "\"alpha\" allowed by \"Alpha\"");
		CHECK(!choicy_allows(&c, "Choicy", true, &why), "\"Choicy\" is not Choicy's \"   Choicy\"");
		CHECK(choicy_allows(&c, "   Choicy", true, &why), "\"   Choicy\" refused");
		choicy_free(&c);
	}

	/* the environment's lists take the place of the process's settings (disabled included); the global list stays */
	setenv("CHOICY_ALLOWED_TWEAKS_OVERRIDE", "Beta:Global", 1);
	EXPECT("/Applications/Game.app/Game", "com.example.game", prefs, "   Choicy,Beta,Plain");
	setenv("CHOICY_OVERWRITE_GLOBAL_TWEAK_CONFIGURATION_OVERRIDE", "1", 1);
	EXPECT("/Applications/Game.app/Game", "com.example.game", prefs, "   Choicy,Beta,Global,Plain");
	unsetenv("CHOICY_ALLOWED_TWEAKS_OVERRIDE");
	setenv("CHOICY_DENIED_TWEAKS_OVERRIDE", "Alpha", 1);
	EXPECT("/Applications/Game.app/Game", "com.example.game", prefs, "   Choicy,Beta,ChoicySB,Global,Plain,PreferenceLoader");
	/* the override, when there, wins over the process's own overwriteGlobalTweakConfiguration */
	setenv("CHOICY_OVERWRITE_GLOBAL_TWEAK_CONFIGURATION_OVERRIDE", "0", 1);
	EXPECT("/Applications/D.app/D", "com.example.deny", prefs, "   Choicy,Beta,ChoicySB,Plain,PreferenceLoader");
	unsetenv("CHOICY_DENIED_TWEAKS_OVERRIDE");
	unsetenv("CHOICY_OVERWRITE_GLOBAL_TWEAK_CONFIGURATION_OVERRIDE");

	/* ElleKit's safe mode (what ChoicySB sets for an application it keeps tweaks out of) */
	CHECK(!substrate_safe_mode(), "safe mode with none set");
	setenv("_SafeMode", "1", 1);
	CHECK(substrate_safe_mode(), "_SafeMode=1");
	setenv("_SafeMode", "0", 1);
	CHECK(!substrate_safe_mode(), "_SafeMode=0");
	unsetenv("_SafeMode");
	setenv("_MSSafeMode", "1", 1);
	CHECK(substrate_safe_mode(), "_MSSafeMode=1");
	unsetenv("_MSSafeMode");

	free_obj(prefs);
	printf("choicy_test: %d checks, %d failed\n", checks, failures);
	return failures != 0;
}
