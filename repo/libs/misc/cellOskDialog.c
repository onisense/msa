/*
 * ps3recomp - cellOskDialog HLE implementation
 *
 * The console's side of the on-screen keyboard. The title loads the dialog, polls
 * cellSysutilCheckCallback until CELL_SYSUTIL_OSKDIALOG_FINISHED arrives at its sysutil callback, and
 * takes the text with UnloadAsync, which CELL_SYSUTIL_OSKDIALOG_UNLOADED confirms.
 *
 * What a person sees and types into is the host's: ps3_osk_host_open / _result / _close, weak symbols a
 * port may define. Without them, or without a window, the dialog answers at once with the default
 * response (cellOskDialogSetDefaultResponse) or the text the title put in, so nothing waits forever.
 */

#include "cellOskDialog.h"
#include "../system/cellSysutil.h"
#include <stdio.h>
#include <string.h>
#include "../../runtime/ppu/ppu_memory.h"   /* vm_write*: guest EA -> host, byte-swapped */
#include "../guest_struct.h"   /* GUEST_EA, vm_read/vm_write: guest EA -> host */

/* The dialog's state, read by the title's threads only: LoadAsync, the poll and UnloadAsync. */
enum { OSK_CLOSED, OSK_TYPING, OSK_FINISHED };
static int  s_state = OSK_CLOSED;
static int  s_host = 0;                     /* the host's window is what we wait for */
static s32  s_result = CELL_OSK_DIALOG_INPUT_FIELD_RESULT_OK;
static char s_default_response[CELL_OSK_MAX_TEXT_LENGTH + 1] = "";

/* Stored input result (UTF-16) */
static CellOskDialogChar s_result_text[CELL_OSK_MAX_TEXT_LENGTH + 1];
static u32               s_result_length = 0;

#if defined(__GNUC__)
__attribute__((weak)) int  ps3_osk_host_open(const u16* prompt, const u16* init, u32 limit, u32 prohibit);   /* 0: no window */
__attribute__((weak)) int  ps3_osk_host_result(u16* out, u32 max);     /* 0 typing, 1 done, 2 cancelled */
__attribute__((weak)) void ps3_osk_host_close(void);
#define OSK_HOST (ps3_osk_host_open && ps3_osk_host_result && ps3_osk_host_close)
#else
static int  ps3_osk_host_open(const u16* p, const u16* i, u32 l, u32 f) { (void)p; (void)i; (void)l; (void)f; return 0; }
static int  ps3_osk_host_result(u16* o, u32 m) { (void)o; (void)m; return 2; }
static void ps3_osk_host_close(void) {}
#define OSK_HOST 0
#endif

static void osk_event(u32 status)
{
    for (int slot = 0; slot < CELL_SYSUTIL_MAX_CALLBACKS; slot++)    /* unregistered slots are skipped there */
        cellSysutilQueueEvent(slot, status, 0);
}
static void osk_finish(s32 result)
{
    s_result = result;
    s_state = OSK_FINISHED;
    osk_event(CELL_SYSUTIL_OSKDIALOG_FINISHED);
}

/* Convert narrow string to UTF-16 (simple ASCII subset) */
static void osk_ascii_to_utf16(const char* src, CellOskDialogChar* dst,
                                u32 maxChars)
{
    u32 i;
    for (i = 0; i < maxChars && src[i] != '\0'; i++)
        dst[i] = (CellOskDialogChar)src[i];
    dst[i] = 0;
}

/* Convert UTF-16 to narrow string for logging (ASCII subset) */
static void osk_utf16_to_ascii(const CellOskDialogChar* src, char* dst,
                                u32 maxChars)
{
    u32 i;
    for (i = 0; i < maxChars && src[i] != 0; i++)
        dst[i] = (src[i] < 128) ? (char)src[i] : '?';
    dst[i] = '\0';
}

/* ---------------------------------------------------------------------------
 * Configuration
 * -----------------------------------------------------------------------*/

/* ---------------------------------------------------------------------------
 * Guest struct access
 *
 * CellOskDialogInputFieldInfo is { CellOskDialogChar* message;
 * CellOskDialogChar* init_text; u32 limit_length; } and
 * CellOskDialogCallbackReturnParam is { s32 result; u32 numCharsResultString;
 * CellOskDialogChar* pResultString; }. Both lead with (or contain) pointers,
 * which the guest stores in four bytes and we in eight, so a cast misplaces
 * every field after the first. The strings are UTF-16 and big-endian, so the
 * code units come across one at a time too.
 * -----------------------------------------------------------------------*/
enum {
    OSKIF_O_MESSAGE = 0, OSKIF_O_INIT_TEXT = 4, OSKIF_O_LIMIT_LENGTH = 8,
    OSKRET_O_RESULT = 0, OSKRET_O_NUMCHARS = 4, OSKRET_O_PRESULTSTRING = 8
};

/* Copy a NUL-terminated big-endian UTF-16 string out of guest memory. */
static u32 osk_guest_utf16(u32 ea, CellOskDialogChar* dst, u32 max)
{
    u32 n = 0;
    if (!ea)
        return 0;
    while (n < max) {
        u16 c = vm_read16(ea + n * 2);
        if (!c)
            break;
        dst[n++] = c;
    }
    dst[n] = 0;
    return n;
}

void cellOskDialogSetDefaultResponse(const char* text)
{
    if (text) {
        strncpy(s_default_response, GUEST_PTR(text, const char*),
                CELL_OSK_MAX_TEXT_LENGTH);
        s_default_response[CELL_OSK_MAX_TEXT_LENGTH] = '\0';
    }
}

/* ---------------------------------------------------------------------------
 * API implementations
 * -----------------------------------------------------------------------*/

/* Not firmware functions (no title imports them); kept for hosts that call them. */
s32 cellOskDialogInit(u32 container) { (void)container; return CELL_OK; }
s32 cellOskDialogEnd(void) { return CELL_OK; }

s32 cellOskDialogLoadAsync(u32 container,
                           const CellOskDialogParam* dialogParam,
                           const CellOskDialogInputFieldInfo* inputFieldInfo)
{
    (void)container;
    if (!dialogParam || !inputFieldInfo)
        return (s32)CELL_OSK_ERROR_PARAM;
    if (s_state != OSK_CLOSED)
        return (s32)CELL_OSK_ERROR_IME_ALREADY_IN_USE;

    const u32 info_ea  = GUEST_EA(inputFieldInfo);
    const u32 prohibit = vm_read32(GUEST_EA(dialogParam) + 16);      /* CellOskDialogParam.prohibitFlgs */
    static CellOskDialogChar message[CELL_OSK_MAX_TEXT_LENGTH + 1], init[CELL_OSK_MAX_TEXT_LENGTH + 1];
    message[0] = init[0] = 0;
    osk_guest_utf16(vm_read32(info_ea + OSKIF_O_MESSAGE), message, CELL_OSK_MAX_TEXT_LENGTH);
    u32 limit = vm_read32(info_ea + OSKIF_O_LIMIT_LENGTH);
    if (limit > CELL_OSK_MAX_TEXT_LENGTH) limit = CELL_OSK_MAX_TEXT_LENGTH;
    s_result_length = osk_guest_utf16(vm_read32(info_ea + OSKIF_O_INIT_TEXT), init, limit);
    memcpy(s_result_text, init, sizeof(init));
    char was[64];
    osk_utf16_to_ascii(init, was, sizeof(was) - 1);
    printf("[cellOskDialog] LoadAsync: up to %u characters, prohibit 0x%X, now \"%s\"\n", limit, prohibit, was);

    osk_event(CELL_SYSUTIL_OSKDIALOG_LOADED);
    s_host = OSK_HOST && ps3_osk_host_open(message, init, limit, prohibit);
    if (s_host) {
        s_state = OSK_TYPING;
        return CELL_OK;
    }
    if (s_default_response[0]) {
        osk_ascii_to_utf16(s_default_response, s_result_text, limit);
        s_result_length = (u32)strlen(s_default_response) < limit ? (u32)strlen(s_default_response) : limit;
    }
    printf("[cellOskDialog] no window for text: answering with %s\n", s_default_response[0] ? "the default response" : "the text it came with");
    osk_finish(CELL_OSK_DIALOG_INPUT_FIELD_RESULT_OK);
    return CELL_OK;
}

/* Called from cellSysutilCheckCallback each time the title polls sysutil. */
void cellOskDialog_tick(void)
{
    if (s_state != OSK_TYPING) return;
    const int r = ps3_osk_host_result(s_result_text, CELL_OSK_MAX_TEXT_LENGTH);
    if (!r) return;
    s_result_length = 0;
    while (s_result_text[s_result_length]) s_result_length++;
    printf("[cellOskDialog] %s, %u characters\n", r == 1 ? "entered" : "cancelled", s_result_length);
    osk_finish(r != 1 ? CELL_OSK_DIALOG_INPUT_FIELD_RESULT_CANCELED
             : s_result_length ? CELL_OSK_DIALOG_INPUT_FIELD_RESULT_OK : CELL_OSK_DIALOG_INPUT_FIELD_RESULT_NO_INPUT_TEXT);
}

/* The text into the title's buffer. numCharsResultString comes in as the room there, the closing zero
 * included, and must not be exceeded. */
static void osk_result_out(u32 res_ea, s32 result)
{
    const u32 room = vm_read32(res_ea + OSKRET_O_NUMCHARS), str_ea = vm_read32(res_ea + OSKRET_O_PRESULTSTRING);
    u32 n = 0;
    if (str_ea && room) {
        for (; n < s_result_length && n + 1 < room; n++)
            vm_write16(str_ea + n * 2, s_result_text[n]);
        vm_write16(str_ea + n * 2, 0);
    }
    vm_write32(res_ea + OSKRET_O_RESULT, (u32)result);
    vm_write32(res_ea + OSKRET_O_NUMCHARS, n);
}

s32 cellOskDialogUnloadAsync(CellOskDialogCallbackReturnParam* result)
{
    if (!result)
        return (s32)CELL_OSK_ERROR_PARAM;
    if (s_state == OSK_CLOSED)
        return (s32)CELL_OSK_ERROR_PARAM;

    if (s_state == OSK_TYPING) s_result = CELL_OSK_DIALOG_INPUT_FIELD_RESULT_ABORT;    /* taken down unfinished */
    osk_result_out(GUEST_EA(result), s_result);
    if (s_host) ps3_osk_host_close();
    s_host = 0;
    s_state = OSK_CLOSED;
    osk_event(CELL_SYSUTIL_OSKDIALOG_UNLOADED);
    return CELL_OK;
}

s32 cellOskDialogGetSize(u32* width, u32* height)
{
    if (!width || !height)
        return (s32)CELL_OSK_ERROR_PARAM;

    /* Standard PS3 OSK dimensions */
    vm_write32((u32)(uintptr_t)width, (u32)640);
    vm_write32((u32)(uintptr_t)height, (u32)240);
    return CELL_OK;
}

s32 cellOskDialogAbort(void)
{
    if (s_state != OSK_TYPING)
        return (s32)CELL_OSK_ERROR_PARAM;
    printf("[cellOskDialog] Abort()\n");
    if (s_host) ps3_osk_host_close();
    osk_finish(CELL_OSK_DIALOG_INPUT_FIELD_RESULT_ABORT);
    return CELL_OK;
}

/* The dialog's looks and languages: the host's window has its own. */
s32 cellOskDialogDisableDimmer(void) { return CELL_OK; }
s32 cellOskDialogSetKeyLayoutOption(u32 option) { (void)option; return CELL_OK; }
s32 cellOskDialogAddSupportLanguage(u32 language) { (void)language; return CELL_OK; }

s32 cellOskDialogSetInitialInputDevice(u32 device)
{
    (void)device;
    return CELL_OK;
}

s32 cellOskDialogSetInitialKeyLayout(u32 layout)
{
    (void)layout;
    printf("[cellOskDialog] SetInitialKeyLayout(%u)\n", layout);
    return CELL_OK;
}

s32 cellOskDialogSetLayoutMode(u32 mode)
{
    (void)mode;
    printf("[cellOskDialog] SetLayoutMode(%u)\n", mode);
    return CELL_OK;
}

s32 cellOskDialogSetSeparateWindowOption(u32 option)
{
    (void)option;
    return CELL_OK;
}

s32 cellOskDialogGetInputText(CellOskDialogCallbackReturnParam* result)
{
    if (!result || s_state == OSK_CLOSED)
        return (s32)CELL_OSK_ERROR_PARAM;
    osk_result_out(GUEST_EA(result), s_result_length ? CELL_OSK_DIALOG_INPUT_FIELD_RESULT_OK
                                                     : CELL_OSK_DIALOG_INPUT_FIELD_RESULT_NO_INPUT_TEXT);
    return CELL_OK;
}
