/*
 * ui_macroins.c — the macro editor's Insert window (DESIGN-MACRO.md §11.11 · §11.15).  See ui_macroins.h.
 *
 * Left: the five groups.  Right: their items under headings.  Below: what the chosen item does and the code it puts in.
 * Every item is a piece of the real API (macro.c) — the blanks it leaves are the pieces it needs from another group.
 */
#include "ui/ui_macroins.h"
#include "ui/ui_draw.h"
#include "ui/ui_palette.h"
#include "ui/layer3_chrome.h"
#include "fs/meta.h"
#include "driver/kbd_dev.h"
#include "tools/macro_screen.h"
#include "tools/evpoint.h"
#include <stdio.h>
#include <string.h>

/* ---- the items ---- */
#define A1(q, d, h)           { q, NULL }, { d, NULL }, { h, 0 }
#define A2(q1, d1, h1, q2, d2, h2) { q1, q2 }, { d1, d2 }, { h1, h2 }
#define NOASK                 { NULL, NULL }, { NULL, NULL }, { 0, 0 }

static mins_item_t fixed[] = {           /* not const: Image from Screen's label follows the caret */
    /* ---- Rules ---- */
    { 0, "New rule", "Rule that starts by itself",
      "A rule: what starts it (on =, a <trigger>) and what it does (run, an <action>).  Its name is for the Rules view, "
      "the Log and invoke().",
      "rule{ name = \"{1}\", on = <trigger>,\n  run = function(ev)\n    <action>\n  end }",
      MI_RULE, MS_CODE, A1("Rule name:", "my_rule", MA_STR) },
    { 0, NULL, "Rule that only invoke() starts",
      "A rule with no trigger: another rule runs it with invoke(\"name\"), or R in the Rules view.",
      "rule{ name = \"{1}\",\n  run = function(ev)\n    <action>\n  end }",
      MI_RULE, MS_CODE, A1("Rule name:", "my_rule", MA_STR) },
    { 0, NULL, "Rule that is off for now",
      "As the first, but off = true: it is read and checked, and does not start by itself (R or invoke() still runs "
      "it).  Take the line out to turn it on.",
      "rule{ name = \"{1}\", off = true, on = <trigger>,\n  run = function(ev)\n    <action>\n  end }",
      MI_RULE, MS_CODE, A1("Rule name:", "my_rule", MA_STR) },

    /* ---- Triggers: what starts a rule ---- */
    { 1, "Keyboard and mouse", "A hotkey is pressed",
      "Starts the rule when the chord is pressed while the guest runs (the guest does not get it).  ev.kind = \"hotkey\".",
      "hotkey(\"{1}\")", MI_TRIGGER, MS_CODE, A1("Hotkey - Ctrl or Alt with a key:", "Ctrl+Alt+F1", MA_HOTKEY) },
    { 1, NULL, "A key is pressed",
      "Starts the rule when you press the key while the guest runs - the guest gets it too.  A chord (ctrl+s) needs the "
      "others held.  ev.name = the key.  The macro's own presses do not start it.",
      "key(\"{1}\")", MI_TRIGGER, MS_CODE, A1("Press the key or the chord", "f5", MA_KEY) },
    { 1, NULL, "A key is pressed - kept from the guest",
      "As above, but the guest never sees the key (the host's hotkeys still do).",
      "key(\"{1}\", { take = true })", MI_TRIGGER, MS_CODE, A1("Press the key or the chord", "f5", MA_KEY) },
    { 1, NULL, "A key goes down or up (to swap keys)",
      "Starts the rule on pressing and on letting go, kept from the guest: ev.down = true / false.  For a key that "
      "works as another one: key_down(...) when ev.down, else key_up(...).",
      "key(\"{1}\", { take = true, up = true })", MI_TRIGGER, MS_CODE, A1("Press the key", "capslock", MA_KEY) },
    { 1, NULL, "A mouse button is pressed",
      "Starts the rule when you press the button while the guest has the mouse - the guest gets it too.  "
      "ev.button = 1 left, 2 right, 3 middle.",
      "mouse_btn({1})", MI_TRIGGER, MS_CODE, A1("Button - 1 left, 2 right, 3 middle:", "3", MA_NUM) },
    { 1, NULL, "A mouse button is pressed - kept from the guest",
      "As above, but the guest never sees the button.  Add up = true to start on letting go too (ev.down).",
      "mouse_btn({1}, { take = true })", MI_TRIGGER, MS_CODE, A1("Button - 1 left, 2 right, 3 middle:", "3", MA_NUM) },
    { 1, NULL, "The mouse wheel turns",
      "Starts the rule when you turn the wheel while the guest has the mouse.  ev.n = notches (more than 0 = up).  "
      "{ take = true } keeps the turn from the guest.",
      "wheel()", MI_TRIGGER, MS_CODE, NOASK },
    { 1, "The screen", "An image appears",
      "Starts the rule when the image comes on the guest's screen (once each time it comes).  ev.dx, ev.dy = how far it moved from where it was picked.",
      "appears(<image>)", MI_TRIGGER, MS_CODE, NOASK },
    { 1, NULL, "An image appears anywhere",
      "As above, but at any place on the screen (it may have moved).  ev.dx, ev.dy = how far from where it was picked.",
      "appears(<image>, { anywhere = true })", MI_TRIGGER, MS_CODE, NOASK },
    { 1, NULL, "An image goes away",
      "Starts the rule when what is on the screen stops being the image.  ev.dx, ev.dy = how far from where it was picked.",
      "changes(<image>)", MI_TRIGGER, MS_CODE, NOASK },
    { 1, NULL, "Text appears (text mode)",
      "Starts the rule when the text shows anywhere on a text-mode screen (DOS and the like).  ev.name = the text.",
      "text(\"{1}\")", MI_TRIGGER, MS_CODE, A1("Text to watch for:", "", MA_STR) },
    { 1, "Time", "Every few seconds",
      "Starts the rule again and again, this many seconds of guest time apart.",
      "every({1})", MI_TRIGGER, MS_CODE, A1("Seconds:", "5", MA_NUM) },
    { 1, NULL, "Once, some seconds after the start",
      "Starts the rule once, this many seconds of guest time after the macros are read.",
      "after({1})", MI_TRIGGER, MS_CODE, A1("Seconds:", "10", MA_NUM) },
    { 1, "The machine", "The machine starts",
      "Starts the rule when the PC is turned on.",
      "machine(\"start\")", MI_TRIGGER, MS_CODE, NOASK },
    { 1, NULL, "A snapshot is loaded",
      "Starts the rule when a snapshot has been loaded.",
      "machine(\"snapshot_loaded\")", MI_TRIGGER, MS_CODE, NOASK },
    { 1, NULL, "Something happens in the PC",
      "Starts the rule on one of the PC's events (a disk read or write, a new screen mode, ...) - the <event> blank "
      "is filled from Data.  ev has the event's values by name (Data shows each event's) and ev.time.",
      "event(<event>)", MI_TRIGGER, MS_CODE, NOASK },
    { 1, NULL, "Guest memory changes",
      "Starts the rule when the guest writes a new value to this memory (a physical address).  ev.value = the new value, ev.old = the bytes before.",
      "mem({1}, {2})", MI_TRIGGER, MS_CODE, A2("Address (as 0x400):", "0x400", MA_NUM, "Bytes to watch:", "1", MA_NUM) },
    { 1, NULL, "An I/O port is written",
      "Starts the rule when the guest writes to this I/O port.",
      "io({1}, \"out\")", MI_TRIGGER, MS_CODE, A1("Port (as 0x60):", "0x60", MA_NUM) },
    { 1, "Other rules", "Another rule sends an event",
      "Starts the rule when a script calls emit(\"name\", ...) (a name of your own, no dot).  ev[1], ev[2] ... = the values emit gave.",
      "event(\"{1}\")", MI_TRIGGER, MS_CODE, A1("Event name:", "done", MA_STR) },

    /* ---- Conditions: a check, for if / while / until ---- */
    { 2, "The screen", "The image is on the screen",
      "True while the image is on the guest's screen now.",
      "matches(<image>)", MI_COND, MS_CODE, NOASK },
    { 2, NULL, "The image is anywhere on the screen",
      "True while the image is at some place on the screen now (where it was found last is looked at first).",
      "matches(<image>, { anywhere = true })", MI_COND, MS_CODE, NOASK },
    { 2, NULL, "The image is not on the screen",
      "True while it is not.",
      "not matches(<image>)", MI_COND, MS_CODE, NOASK },
    { 2, NULL, "The text is on the screen",
      "True while the text shows anywhere on a text-mode screen.",
      "has_text(\"{1}\")", MI_COND, MS_CODE, A1("Text:", "", MA_STR) },
    { 2, "Values", "A variable has a value",
      "True when vars.NAME is the value (vars keep values between rules while the PC runs).",
      "vars.{1} == {2}", MI_COND, MS_CODE, A2("Variable name:", "count", MA_NAME, "Value (a number, or \"text\"):", "0", MA_RAW) },
    { 2, "Joining checks", "Both are true",
      "True when the two checks are both true.",
      "(<condition> and <condition>)", MI_COND, MS_CODE, NOASK },
    { 2, NULL, "Either is true",
      "True when one of the two checks (or both) is true.",
      "(<condition> or <condition>)", MI_COND, MS_CODE, NOASK },
    { 2, NULL, "It is not true",
      "True when the check is false.",
      "not (<condition>)", MI_COND, MS_CODE, NOASK },

    /* ---- Actions ---- */
    { 3, "Keyboard", "Press a key",
      "Presses a key or a chord in the guest and lets go after the time given.  A game that reads the keyboard "
      "only now and then needs a longer press (0.1 s or more) - a short one can come and go unseen.",
      "press(\"{1}\", {2})", MI_ACTION, MS_CODE,
      A2("Press the key or the chord", "enter", MA_KEY, "Hold it down for (seconds):", "0.1", MA_NUM) },
    { 3, NULL, "Type text",
      "Types the text key by key (\\n is Enter).  Each key is down for the time given, and as long again before the "
      "next - make it longer for a game that misses keys.",
      "type_text(\"{1}\", {2})", MI_ACTION, MS_CODE,
      A2("Text to type (\\n = Enter):", "", MA_TEXT, "Each key down for (seconds):", "0.05", MA_NUM) },
    { 3, NULL, "Hold a key down",
      "Presses a key (or a chord) and keeps it down - while other actions run - until Let go of a key.",
      "key_down(\"{1}\")", MI_ACTION, MS_CODE, A1("Press the key or the chord", "shift", MA_KEY) },
    { 3, NULL, "Let go of a key",
      "Lets go of a key held down (the macro lets go of every key it holds when it ends, too).",
      "key_up(\"{1}\")", MI_ACTION, MS_CODE, A1("Press the key", "shift", MA_KEY) },
    { 3, "Mouse", "Click",
      "Presses a mouse button where the guest's pointer is and lets go after the time given.",
      "click({1}, {2})", MI_ACTION, MS_CODE,
      A2("Button - 1 left, 2 right, 3 middle:", "1", MA_NUM, "Hold it down for (seconds):", "0.1", MA_NUM) },
    { 3, NULL, "Double-click",
      "Two clicks of the button, 0.1 s apart.",
      "click({1}, 0.05, 2)", MI_ACTION, MS_CODE, A1("Button - 1 left, 2 right, 3 middle:", "1", MA_NUM) },
    { 3, NULL, "Press a mouse button and keep it down",
      "For dragging: the button stays down while the mouse moves, until Let go of a mouse button.",
      "mouse_button({1}, true)", MI_ACTION, MS_CODE, A1("Button - 1 left, 2 right, 3 middle:", "1", MA_NUM) },
    { 3, NULL, "Let go of a mouse button",
      "Lets go of a button held down.",
      "mouse_button({1}, false)", MI_ACTION, MS_CODE, A1("Button - 1 left, 2 right, 3 middle:", "1", MA_NUM) },
    { 3, NULL, "Move the mouse",
      "Moves the guest's pointer by this much at once (to the right and down; less than 0 = left, up).",
      "mouse_move({1})", MI_ACTION, MS_CODE, A1("Move by x, y:", "10, 0", MA_RAW) },
    { 3, NULL, "Move the pointer to a place",
      "Brings the guest's pointer to this pixel of its picture (0, 0 = top left).  It gives true, or false when it "
      "could not (text mode).  The first time it may run the pointer into the corners to find it: 3-4 seconds.",
      "mouse_to({1})", MI_ACTION, MS_CODE, A1("The place - x, y:", "320, 240", MA_RAW) },
    { 3, NULL, "Move the mouse over time",
      "Moves it by this much in small steps over the time given - for a game or a drag that follows the movement.",
      "mouse_glide({1}, {2})", MI_ACTION, MS_CODE,
      A2("Move by x, y:", "100, 0", MA_RAW, "Over (seconds):", "0.5", MA_NUM) },
    { 3, NULL, "Turn the wheel",
      "Turns the mouse wheel this many notches (more than 0 = up, less = down).",
      "mouse_wheel({1})", MI_ACTION, MS_CODE, A1("Notches:", "1", MA_NUM) },
    { 3, "Keyboard and mouse", "Record Input...",
      "Runs the guest and writes down the keys and the mouse you give it, until the menu hotkey - then they go in "
      "here.",
      "", MI_ACTION, MS_RECORD, NOASK },
    { 3, "Wait", "Wait",
      "Waits this many seconds of guest time.",
      "sleep({1})", MI_ACTION, MS_CODE, A1("Seconds:", "1", MA_NUM) },
    { 3, NULL, "Wait for an image",
      "Waits until the image is on the screen (at most this many seconds; at once if it already is).  It gives true, dx, dy "
      "(how far from where it was picked) - local ok, dx, dy = wait_appears(...).",
      "wait_appears(<image>, {1})", MI_ACTION, MS_CODE, A1("At most how many seconds:", "10", MA_NUM) },
    { 3, NULL, "Wait for an image anywhere",
      "As above, but at any place on the screen.  local ok, dx, dy = ... gives how far it is from where it was picked.",
      "wait_appears(<image>, {1}, { anywhere = true })", MI_ACTION, MS_CODE, A1("At most how many seconds:", "10", MA_NUM) },
    { 3, NULL, "Wait for an image to go",
      "Waits until what is on the screen stops being the image.",
      "wait_changes(<image>, {1})", MI_ACTION, MS_CODE, A1("At most how many seconds:", "10", MA_NUM) },
    { 3, NULL, "Wait for text (text mode)",
      "Waits until the text shows on a text-mode screen.",
      "wait_text(\"{1}\", {2})", MI_ACTION, MS_CODE, A2("Text:", "", MA_STR, "At most how many seconds:", "10", MA_NUM) },
    { 3, NULL, "Wait for something in the PC",
      "Waits for one of the PC's events (the <event> blank is filled from Data).",
      "wait_event(<event>, {1})", MI_ACTION, MS_CODE, A1("At most how many seconds:", "10", MA_NUM) },
    { 3, "Tell", "Show a message",
      "A message for a moment over the guest's screen.",
      "toast(\"{1}\")", MI_ACTION, MS_CODE, A1("Message:", "", MA_STR) },
    { 3, NULL, "Write in the Log",
      "A line in the macro Log (F6 in this app).",
      "log(\"{1}\")", MI_ACTION, MS_CODE, A1("Text:", "", MA_STR) },
    { 3, NULL, "Beep",
      "A short tone from the host's sound.",
      "beep()", MI_ACTION, MS_CODE, NOASK },
    { 3, NULL, "Play a sound file",
      "Plays a .WAV from the MACRO folder.",
      "play(\"{1}\")", MI_ACTION, MS_CODE, A1("File in the MACRO folder:", "DONE.WAV", MA_STR) },
    { 3, NULL, "Take a screenshot",
      "Saves the guest's screen as a screenshot.",
      "screenshot()", MI_ACTION, MS_CODE, NOASK },
    { 3, "Rules and values", "Run another rule",
      "Starts the rule of that name (an off rule too) and goes on at once.  Values after the name reach it as ev[1] ...",
      "invoke(\"{1}\")", MI_ACTION, MS_CODE, A1("Rule name:", "", MA_STR) },
    { 3, NULL, "Run another rule and wait for it",
      "As a subroutine: starts it and waits until it ends.  local ok, a, b = call(...) - ok true and what its run "
      "returned, or false and why (it did not start, or failed).",
      "call(\"{1}\")", MI_ACTION, MS_CODE, A1("Rule name:", "", MA_STR) },
    { 3, NULL, "Send an event",
      "Starts the rules whose trigger is event(\"name\").",
      "emit(\"{1}\")", MI_ACTION, MS_CODE, A1("Event name (no dot):", "done", MA_STR) },
    { 3, NULL, "Set a variable",
      "vars.NAME = a value - other rules can check it while the PC runs.",
      "vars.{1} = {2}", MI_ACTION, MS_CODE, A2("Variable name:", "count", MA_NAME, "Value (a number, or \"text\"):", "0", MA_RAW) },
    { 3, NULL, "Keep a value for next time",
      "persist.NAME = a value - kept in the machine's folder, there after the PC is turned off.",
      "persist.{1} = {2}", MI_ACTION, MS_CODE, A2("Name:", "count", MA_NAME, "Value (a number, or \"text\"):", "0", MA_RAW) },
    { 3, "If (holds actions)", "If ... then",
      "Does the <action> only when the <condition> is true.",
      "if <condition> then\n  <action>\nend", MI_ACTION, MS_CODE, NOASK },
    { 3, NULL, "If ... then ... else",
      "One <action> when it is true, the other when it is not.",
      "if <condition> then\n  <action>\nelse\n  <action>\nend", MI_ACTION, MS_CODE, NOASK },
    { 3, NULL, "If ... elseif ... else",
      "The first check that is true chooses; else the last <action>.",
      "if <condition> then\n  <action>\nelseif <condition> then\n  <action>\nelse\n  <action>\nend", MI_ACTION, MS_CODE, NOASK },
    { 3, "Loops (hold actions)", "Some times",
      "Does the <action> this many times.",
      "for i = 1, {1} do\n  <action>\nend", MI_ACTION, MS_CODE, A1("How many times:", "3", MA_NUM) },
    { 3, NULL, "While a check is true",
      "Does the <action> again and again while the <condition> is true (checked first).",
      "while <condition> do\n  <action>\n  sleep(0.1)\nend", MI_ACTION, MS_CODE, NOASK },
    { 3, NULL, "Until a check is true",
      "Does the <action>, then again until the <condition> is true.",
      "repeat\n  <action>\n  sleep(0.1)\nuntil <condition>", MI_ACTION, MS_CODE, NOASK },
    { 3, NULL, "Forever",
      "Does the <action> again and again, until the macros stop (the sleep keeps it from hogging the engine).",
      "while true do\n  <action>\n  sleep(1)\nend", MI_ACTION, MS_CODE, NOASK },

    /* ---- Data ---- */
    { 4, "Images", "Image from Screen...",
      "Pick areas on the guest's screen: small ones are written in the script, big ones go in a file.",
      "", MI_IMAGE, MS_PICK, NOASK },
};
#define NFIXED (sizeof fixed / sizeof fixed[0])

/* the Data group's lists: the image files there are · the PC's events · key names */
#define MAX_DYN 160
static mins_item_t dyn[MAX_DYN];
static char        dyn_code[MAX_DYN][48], dyn_label[MAX_DYN][48], dyn_desc[MAX_DYN][200];
static UINT32      ndyn;


/* ev's fields — the last group of Data (after the lists, which follow the heading before them) */
static const struct { const char *label, *desc, *code; } ev_items[] = {
    { "ev.kind",
      "Every trigger: what started the rule - the trigger's name (\"key\", \"appears\", \"every\", \"event\" ...), "
      "or \"invoke\" for Run Now and invoke().",
      "ev.kind" },
    { "ev.name",
      "The name in the trigger: the image, the text, the event, the key, or \"start\" / \"snapshot_loaded\".",
      "ev.name" },
    { "ev.dx, ev.dy",
      "appears() / changes(): how far the image is from where it was picked (0, 0 = the same place; it can move with "
      "anywhere = true).  A place on the picked picture + dx, dy = that place now.",
      "ev.dx, ev.dy" },
    { "ev.down",
      "key() / mouse_btn() with up = true: true when pressed, false when let go.",
      "ev.down" },
    { "ev.button",
      "mouse_btn(): which button - 1 left, 2 right, 3 middle.",
      "ev.button" },
    { "ev.n",
      "wheel(): the notches turned (more than 0 = up).",
      "ev.n" },
    { "ev[1]",
      "event(\"name\"): the first value emit() gave (ev[2] the next ...).  A PC event has its values by name - see its "
      "line under The PC's events.",
      "ev[1]" },
    { "ev.time",
      "A PC event: when it came, in seconds of guest time.",
      "ev.time" },
    { "ev.value",
      "mem(): the new value (its first 4 bytes as a number) - ev.bytes is the bytes now, ev.old before.",
      "ev.value" },
};

/* Data's groups after the lists (a list has no heading of its own: it goes under the one before) */
static const mins_item_t keycap = { 4, "Keys", "A key or a chord - press it...",
    "Its name, as press(), key_down() and key() take it: press the key (or hold Ctrl, Alt, Shift and press one) - "
    "Enter and Esc too.  The code comes next, to check.",
    "\"{1}\"", MI_KEY, MS_CODE, A1("Press the key or the chord", "", MA_KEY) };

static void add_dyn(const char *group, const char *label, const char *code, const char *desc, UINT8 kind)
{
    if (ndyn >= MAX_DYN) return;
    snprintf(dyn_label[ndyn], sizeof dyn_label[ndyn], "%s", label);
    snprintf(dyn_code[ndyn], sizeof dyn_code[ndyn], "%s", code);
    snprintf(dyn_desc[ndyn], sizeof dyn_desc[ndyn], "%s", desc);
    dyn[ndyn] = (mins_item_t){ 4, group, dyn_label[ndyn], dyn_desc[ndyn], dyn_code[ndyn], kind, MS_CODE, NOASK };
    ndyn++;
}

static void build_dyn(void)
{
    ndyn = 0;
    char nm[MAX_DYN][40]; UINT32 n = 0;
    meta_dir_t *d = NULL;
    if (meta_is_mounted() && !EFI_ERROR(meta_opendir(MSCR_DIR, &d)) && d) {
        meta_dirent_t e; BOOLEAN eof = FALSE;
        while (n < 64 && !EFI_ERROR(meta_readdir(d, &e, &eof)) && !eof) {
            const size_t l = strlen(e.name);
            if (e.is_dir || l < 5 || l - 4 >= sizeof nm[0] || strcasecmp(e.name + l - 4, ".REF")) continue;
            memcpy(nm[n], e.name, l - 4); nm[n][l - 4] = 0; n++;
        }
        meta_closedir(d);
    }
    for (UINT32 i = 1; i < n; i++) for (UINT32 j = i; j > 0 && strcmp(nm[j - 1], nm[j]) > 0; j--) {   /* a few: by name */
        char t[40]; memcpy(t, nm[j], sizeof t); memcpy(nm[j], nm[j - 1], sizeof t); memcpy(nm[j - 1], t, sizeof t);
    }
    for (UINT32 i = 0; i < n; i++) {
        char c[48]; snprintf(c, sizeof c, "image(\"%s\")", nm[i]);
        add_dyn(NULL, nm[i], c, "An image picked before (MACRO/SCREEN/NAME.REF) - Image from Screen on it picks it again.", MI_IMAGE);
    }
    if (ndyn < MAX_DYN) dyn[ndyn++] = keycap;                   /* the helpers together: Images, Keys */
    BOOLEAN first = TRUE;
    for (int p = 0; evp_desc(p); p++) {
        const evp_desc_t *e = evp_desc(p);
        if (!strncmp(e->name, "io.", 3)) continue;                    /* io(port) is its own trigger */
        char c[48]; snprintf(c, sizeof c, "\"%s\"", e->name);
        char d[200]; size_t dn = (size_t)snprintf(d, sizeof d, "%s.  ev:", e->what);   /* and what the rule gets */
        for (int f = 0; f < EVP_MAX_FIELDS && e->field[f] && dn < sizeof d; f++) dn += (size_t)snprintf(d + dn, sizeof d - dn, " ev.%s", e->field[f]);
        if (e->text && dn < sizeof d) dn += (size_t)snprintf(d + dn, sizeof d - dn, " ev.%s", e->text);
        if (dn < sizeof d) snprintf(d + dn, sizeof d - dn, " ev.time");
        add_dyn(first ? "The PC's events" : NULL, e->name, c, d, MI_EVENT);
        first = FALSE;
    }
    for (UINT32 i = 0; i < sizeof ev_items / sizeof ev_items[0]; i++)
        add_dyn(i ? NULL : "The event that started the rule (ev)", ev_items[i].label, ev_items[i].code, ev_items[i].desc, MI_VALUE);
}

static const mins_item_t *item(UINT32 i) { return i < NFIXED ? &fixed[i] : i < NFIXED + ndyn ? &dyn[i - NFIXED] : NULL; }
static UINT32 nitems(void) { return (UINT32)NFIXED + ndyn; }

#define NCAT 5
static const char *const cat_name[NCAT] = { "Rules", "Triggers", "Conditions", "Actions", "Data" };
static const char *const blank_names[MI_KINDS] = { NULL, "trigger", "condition", "action", "image", "event", "key", NULL };

void ui_macroins_pick_label(BOOLEAN again)
{
    for (UINT32 i = 0; i < NFIXED; i++)
        if (fixed[i].special == MS_PICK) fixed[i].label = again ? "Image from Screen (edit this one)..." : "Image from Screen...";
}

mins_kind_t ui_macroins_blank_kind(const char *name, UINT32 n)
{
    for (int k = 1; k < MI_KINDS; k++) if (blank_names[k] && strlen(blank_names[k]) == n && !memcmp(blank_names[k], name, n)) return (mins_kind_t)k;
    return MI_KINDS;
}
const char *ui_macroins_blank_name(mins_kind_t k) { return k < MI_KINDS ? blank_names[k] : NULL; }

/* ---- the window ---- */
#define BX 2
#define BY 2
#define BW 76
#define BH 20
#define LX (BX + 2)              /* the groups */
#define LW 12
#define RX (BX + LW + 4)         /* the items */
#define RW (BX + BW - 2 - RX)
#define RY (BY + 1)
#define RVIS (BH - 8)            /* item rows */
#define DY (BY + BH - 6)         /* the description · the code */

static BOOLEAN open_, comment_ = FALSE, right_;
static int     cat;
static UINT32  sel[NCAT], scroll[NCAT];
static mins_kind_t blank_ = MI_KINDS;
static const mins_item_t *taken;

BOOLEAN ui_macroins_is_open(void) { return open_; }
void    ui_macroins_close(void) { open_ = FALSE; }
BOOLEAN ui_macroins_comment(void) { return comment_; }
const mins_item_t *ui_macroins_take(void) { const mins_item_t *t = taken; taken = NULL; return t; }

/* the rows of a group: an item index, or a heading (-1 - its item) */
static UINT32 rows_of(int c, INT32 *out, UINT32 cap)
{
    UINT32 n = 0;
    for (UINT32 i = 0; i < nitems() && n < cap; i++) {
        const mins_item_t *it = item(i);
        if (it->cat != c) continue;
        if (it->group && n < cap) out[n++] = -1 - (INT32)i;
        if (n < cap) out[n++] = (INT32)i;
    }
    return n;
}

static BOOLEAN fits(const mins_item_t *it) { return blank_ == MI_KINDS || it->kind == blank_; }

static void fix_sel(int dir)
{
    INT32 r[256]; const UINT32 n = rows_of(cat, r, 256);
    if (!n) return;
    if (sel[cat] >= n) sel[cat] = n - 1;
    for (UINT32 k = 0; k < n && r[sel[cat]] < 0; k++) {
        if (dir < 0 && sel[cat] == 0) dir = 1;
        if (dir >= 0 && sel[cat] + 1 >= n) dir = -1;
        sel[cat] = (UINT32)((INT32)sel[cat] + (dir < 0 ? -1 : 1));
    }
    if (sel[cat] < scroll[cat]) scroll[cat] = sel[cat] && r[sel[cat] - 1] < 0 ? sel[cat] - 1 : sel[cat];
    if (sel[cat] >= scroll[cat] + RVIS) scroll[cat] = sel[cat] - RVIS + 1;
}

void ui_macroins_open(mins_kind_t blank)
{
    build_dyn();
    blank_ = blank; taken = NULL; open_ = TRUE;
    if (blank < MI_KINDS) {                                     /* where its items are: the first that fits */
        INT32 r[256];
        for (int c = 0; c < NCAT; c++) {
            const UINT32 n = rows_of(c, r, 256);
            for (UINT32 k = 0; k < n; k++) if (r[k] >= 0 && fits(item((UINT32)r[k]))) { cat = c; sel[c] = k; scroll[c] = 0; goto found; }
        }
    }
found:
    right_ = TRUE;
    fix_sel(1);
}

static void choose(void)
{
    INT32 r[256]; const UINT32 n = rows_of(cat, r, 256);
    if (!n || sel[cat] >= n || r[sel[cat]] < 0) return;
    const mins_item_t *it = item((UINT32)r[sel[cat]]);
    if (!fits(it)) return;                                      /* dimmed: the bottom says what fits */
    taken = it; open_ = FALSE;
}

void ui_macroins_key(UINT16 key, BOOLEAN shift)
{
    const UINT8 sc = (UINT8)KBD_KEY_CODE(key);
    const BOOLEAN e0 = KBD_KEY_IS_E0(key) != 0;
    INT32 r[256]; const UINT32 n = rows_of(cat, r, 256);
    if (!e0 && sc == 0x01) { open_ = FALSE; return; }            /* Esc */
    if (!e0 && sc == 0x39) { comment_ = !comment_; return; }     /* Space */
    if (!e0 && sc == 0x0F) { right_ = !right_; return; }         /* Tab */
    if (sc == 0x1C) { if (!right_) right_ = TRUE; else choose(); return; }
    if (!e0) return;
    switch (sc) {
    case 0x4B: right_ = FALSE; break;
    case 0x4D: right_ = TRUE; break;
    case 0x48:
        if (!right_) { cat = (cat + NCAT - 1) % NCAT; fix_sel(1); break; }
        if (sel[cat]) { sel[cat]--; fix_sel(-1); }
        break;
    case 0x50:
        if (!right_) { cat = (cat + 1) % NCAT; fix_sel(1); break; }
        if (sel[cat] + 1 < n) { sel[cat]++; fix_sel(1); }
        break;
    case 0x47: sel[cat] = 0; fix_sel(1); break;
    case 0x4F: sel[cat] = n ? n - 1 : 0; fix_sel(-1); break;
    case 0x49: sel[cat] = sel[cat] > RVIS ? sel[cat] - RVIS : 0; fix_sel(-1); break;
    case 0x51: sel[cat] = sel[cat] + RVIS < n ? sel[cat] + RVIS : (n ? n - 1 : 0); fix_sel(1); break;
    default: break;
    }
    (void)shift;
}

void ui_macroins_click(INT32 col, INT32 row)
{
    if (col >= LX - 1 && col < LX + LW && row >= RY + 1 && row < RY + 1 + NCAT) { cat = row - RY - 1; right_ = FALSE; fix_sel(1); return; }
    if (col >= RX - 1 && col < RX + RW && row >= RY && row < RY + RVIS) {
        INT32 r[256]; const UINT32 n = rows_of(cat, r, 256);
        const UINT32 k = scroll[cat] + (UINT32)(row - RY);
        if (k >= n || r[k] < 0) return;
        right_ = TRUE;
        if (k == sel[cat]) choose(); else sel[cat] = k;
        return;
    }
    if (row == DY + 4 && col >= BX + 2 && col < BX + 30) { comment_ = !comment_; return; }
    if (col < BX || col >= BX + BW || row < BY || row >= BY + BH) open_ = FALSE;   /* outside: closes */
}

void ui_macroins_hover(INT32 col, INT32 row) { (void)col; (void)row; }

void ui_macroins_wheel(INT32 notches)
{
    INT32 r[256]; const UINT32 n = rows_of(cat, r, 256);
    const INT32 t = (INT32)sel[cat] - notches * 3;
    sel[cat] = t < 0 ? 0 : (UINT32)t >= n ? (n ? n - 1 : 0) : (UINT32)t;
    fix_sel(notches > 0 ? -1 : 1);
}

static void put(surface_t *s, UINT32 col, UINT32 row, const char *t, UINT32 fg, UINT32 bg, UINT32 maxc)
{
    char b[160]; snprintf(b, sizeof b, "%.*s", (int)(maxc < sizeof b - 1 ? maxc : sizeof b - 1), t);
    ui_draw_string(s, col, row, b, fg, bg);
}

/* a line of text over `rows` rows of `w` (breaks at spaces) */
static void put_wrapped(surface_t *s, UINT32 col, UINT32 row, const char *t, UINT32 w, UINT32 rows, UINT32 fg)
{
    for (UINT32 r = 0; r < rows && *t; r++) {
        UINT32 k = (UINT32)strlen(t);
        if (k > w) { k = w; for (UINT32 j = w; j > w / 2; j--) if (t[j] == ' ') { k = j; break; } }
        char b[160]; snprintf(b, sizeof b, "%.*s", (int)k, t);
        if (r + 1 == rows && t[k] && k > 3) { b[k - 3] = '.'; b[k - 2] = '.'; b[k - 1] = '.'; }
        ui_draw_string(s, col, row + r, b, fg, UI_PAL_BODY_BG);
        t += k; while (*t == ' ') t++;
    }
}

void ui_macroins_draw(surface_t *s)
{
    if (!open_) return;
    ui_fill_rect(s, (BX + 1) * UI_CELL_W, (BY + BH) * UI_CELL_H, BW * UI_CELL_W, UI_CELL_H, CGA_DARK_GRAY);   /* shadow */
    ui_fill_rect(s, (BX + BW) * UI_CELL_W, (BY + 1) * UI_CELL_H, UI_CELL_W, BH * UI_CELL_H, CGA_DARK_GRAY);
    layer3_inner_body_box(s, BX, BY, BW, BH);
    char t[96];
    snprintf(t, sizeof t, blank_ < MI_KINDS ? " Insert - fills <%s> " : " Insert ", blank_ < MI_KINDS ? blank_names[blank_] : "");
    put(s, BX + (BW - (UINT32)strlen(t)) / 2, BY, t, UI_PAL_BODY_ACCENT, UI_PAL_BODY_BG, BW);
    /* the groups */
    for (int c = 0; c < NCAT; c++) {
        const BOOLEAN on = c == cat;
        const UINT32 bg = on ? (right_ ? CGA_DARK_GRAY : UI_PAL_SELECT_BG) : UI_PAL_BODY_BG;
        const UINT32 fg = on ? (right_ ? CGA_WHITE : UI_PAL_SELECT_TEXT) : UI_PAL_BODY_TEXT;
        ui_fill_rect(s, (LX - 1) * UI_CELL_W, (RY + 1 + c) * UI_CELL_H, (LW + 1) * UI_CELL_W, UI_CELL_H, bg);
        put(s, LX, RY + 1 + c, cat_name[c], fg, bg, LW);
    }
    for (UINT32 y = BY + 1; y < DY - 1; y++) ui_draw_char(s, (RX - 2) * UI_CELL_W, y * UI_CELL_H, 0xB3, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    /* the items */
    INT32 r[256]; const UINT32 n = rows_of(cat, r, 256);
    for (UINT32 k = 0; k < RVIS && scroll[cat] + k < n; k++) {
        const INT32 v = r[scroll[cat] + k];
        const UINT32 y = RY + k;
        if (v < 0) { put(s, RX - 1, y, item((UINT32)(-1 - v))->group, CGA_YELLOW, UI_PAL_BODY_BG, RW); continue; }
        const mins_item_t *it = item((UINT32)v);
        const BOOLEAN on = scroll[cat] + k == sel[cat], ok = fits(it);
        const UINT32 bg = on ? (right_ ? UI_PAL_SELECT_BG : CGA_DARK_GRAY) : UI_PAL_BODY_BG;
        const UINT32 fg = on ? (right_ ? UI_PAL_SELECT_TEXT : CGA_WHITE) : ok ? UI_PAL_BODY_TEXT : CGA_DARK_GRAY;
        ui_fill_rect(s, RX * UI_CELL_W, y * UI_CELL_H, (RW - 1) * UI_CELL_W, UI_CELL_H, bg);
        put(s, RX + 1, y, it->label, fg, bg, RW - 3);
    }
    if (n > RVIS) {                                             /* more above / below */
        if (scroll[cat]) ui_draw_char(s, (RX + RW - 1) * UI_CELL_W, RY * UI_CELL_H, 0x1E, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
        if (scroll[cat] + RVIS < n) ui_draw_char(s, (RX + RW - 1) * UI_CELL_W, (RY + RVIS - 1) * UI_CELL_H, 0x1F, UI_PAL_BODY_FRAME, UI_PAL_BODY_BG);
    }
    /* the chosen one: what it does · its code */
    ui_fill_rect(s, (BX + 1) * UI_CELL_W, (DY - 1) * UI_CELL_H + UI_CELL_H / 2, (BW - 2) * UI_CELL_W, 1, UI_PAL_BODY_FRAME);
    if (n && sel[cat] < n && r[sel[cat]] >= 0) {
        const mins_item_t *it = item((UINT32)r[sel[cat]]);
        if (!fits(it)) {
            snprintf(t, sizeof t, "This is not a <%s> - the items that fill it are the bright ones.", blank_names[blank_]);
            put_wrapped(s, BX + 2, DY, t, BW - 4, 2, CGA_YELLOW);
        } else put_wrapped(s, BX + 2, DY, it->desc, BW - 4, 3, UI_PAL_BODY_TEXT);
        const char *c = it->special == MS_PICK ? "image{ ... }  or  image(\"NAME\")" : it->special == MS_RECORD ? "press(...)  type_text(...)  sleep(...) ..." : it->code;
        char line[96]; UINT32 k = 0; const char *p = c;
        while (*p && *p != '\n' && k < sizeof line - 6) {
            if (p[0] == '{' && (p[1] == '1' || p[1] == '2') && p[2] == '}') {          /* a value: its first one */
                const char *d = it->def[p[1] - '1'];
                for (d = d && d[0] ? d : "..."; *d && k < sizeof line - 6; ) line[k++] = *d++;
                p += 3; continue;
            }
            line[k++] = *p++;
        }
        if (*p == '\n') { memcpy(line + k, " ...", 4); k += 4; }
        line[k] = 0;
        put(s, BX + 2, DY + 3, line, CGA_LIGHT_CYAN, UI_PAL_BODY_BG, BW - 4);
    }
    snprintf(t, sizeof t, "[%c] With a comment line", comment_ ? 'x' : ' ');
    put(s, BX + 2, DY + 4, t, UI_PAL_BODY_TEXT, UI_PAL_BODY_BG, 30);
}

void ui_macroins_botbar(surface_t *s)
{
    layer3_botbar_slot(s, 1,  "Enter", "Insert");
    layer3_botbar_slot(s, 15, "Tab", "Groups / Items");
    layer3_botbar_slot(s, 35, "Space", "Comment line");
    layer3_botbar_slot(s, 64, "Esc", "Close");
}
