/*
 * ps3recomp - cellUserInfo HLE implementation
 *
 * Reports a single default user (ID=00000001). Its name is the player's name
 * (np_psnr_identity), or "User" when none is set.
 */

#include "cellUserInfo.h"
#include "cellSysutil.h"          /* cellSysutilQueueGuestCallbackArgs */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "../../runtime/memory/vm.h"         /* vm_commit */
#include "../../runtime/ppu/ppu_memory.h"   /* vm_base (guest mem) */
/* HLE args arrive as guest effective addresses; translate before deref. */
#define GUEST_PTR(p, T) ((T)((p) ? (void*)(vm_base + (uint32_t)(uintptr_t)(p)) : (void*)0))
/* The guest is big-endian; u32 fields we write into guest structs must be stored
 * byte-swapped or the guest reads them mangled (e.g. a count of 1 read as
 * 0x01000000 = 16.7M, blowing up the caller's enumeration loop). */
#define BE32(v) ( (((uint32_t)(v) & 0x000000FFu) << 24) | (((uint32_t)(v) & 0x0000FF00u) << 8) | \
                  (((uint32_t)(v) & 0x00FF0000u) >> 8) | (((uint32_t)(v) & 0xFF000000u) >> 24) )

/* ---------------------------------------------------------------------------
 * Internal state
 * -----------------------------------------------------------------------*/

/* The emulated PS3 has one user */
#define EMU_USER_ID     CELL_USERINFO_DEFAULT_USER_ID
#define EMU_HOME_DIR    "/dev_hdd0/home/00000001"

/* The CellUserInfoUserStat a selection callback is given: guest scratch below the
 * user allocations, after the regions of cellSaveData.c and cellGame.c. */
#define USERINFO_SCRATCH 0x02530000u

const char* np_psnr_identity(void);      /* libs/network/np_psnr.c */

static void write_stat(u32 ea)
{
    const char* nick = np_psnr_identity();
    vm_commit(ea, (u32)sizeof(CellUserInfoUserStat));
    vm_write32(ea, EMU_USER_ID);
    char* name = (char*)(vm_base + ea + 4);
    memset(name, 0, CELL_USERINFO_USERNAME_SIZE);
    strncpy(name, nick ? nick : "User", CELL_USERINFO_USERNAME_SIZE - 1);
}

/* ---------------------------------------------------------------------------
 * API implementations
 * -----------------------------------------------------------------------*/

s32 cellUserInfoGetStat(u32 id, CellUserInfoUserStat* stat)
{
    const u32 ea = (u32)(uintptr_t)stat;
    if (!ea)
        return (s32)CELL_USERINFO_ERROR_PARAM;
    if (id != CELL_USERINFO_CURRENT_USER_ID && id != EMU_USER_ID)
        return (s32)CELL_USERINFO_ERROR_NOUSER;

    write_stat(ea);
    printf("[cellUserInfo] GetStat(id=%u) -> user %u '%s'\n", id, EMU_USER_ID, (const char*)(vm_base + ea + 4));
    return CELL_OK;
}

s32 cellUserInfoGetList(u32* listNum, CellUserInfoUserList* list, u32* currentUser)
{
    printf("[cellUserInfo] GetList()\n");
    u32* listNum_h = GUEST_PTR(listNum, u32*);
    CellUserInfoUserList* list_h = GUEST_PTR(list, CellUserInfoUserList*);
    u32* currentUser_h = GUEST_PTR(currentUser, u32*);

    if (listNum_h)
        *listNum_h = BE32(1);

    if (list_h) {
        memset(list_h, 0, sizeof(CellUserInfoUserList));
        list_h->userId[0] = BE32(EMU_USER_ID);
    }

    if (currentUser_h)
        *currentUser_h = BE32(EMU_USER_ID);

    return CELL_OK;
}

/* The system's "choose a user" window. There is one user, so there is nothing to
 * choose and no window: the answer is that user. As on the console it comes from
 * a cellSysutilCheckCallback poll, never from inside the call: a title may wait
 * for it in another thread, after setting its own "waiting" flag.
 *
 * A second player who picks the user of the first one is the title's business.
 * MotorStorm Apocalypse makes a guest "<name>(1)" of him and lets him race. */
static s32 select_user(const char* tag, int nobody, u32 func, u32 userdata)
{
    write_stat(USERINFO_SCRATCH);
    const s32 result = nobody ? (s32)CELL_USERINFO_ERROR_NOUSER : CELL_USERINFO_RET_OK;
    const u64 args[8] = {(u64)(s64)result, USERINFO_SCRATCH, userdata, 0, 0, 0, 0, 0};
    printf("[cellUserInfo] %s(cb=0x%08X, userdata=0x%08X) -> %s\n", tag, func, userdata,
           nobody ? "no such user" : (const char*)(vm_base + USERINFO_SCRATCH + 4));
    return cellSysutilQueueGuestCallbackArgs(func, args);
}

s32 cellUserInfoSelectUser_ListType(u32 listType, u32 funcSelect, u32 container, u32 userdata)
{
    (void)container;
    if (!listType || !funcSelect)
        return (s32)CELL_USERINFO_ERROR_PARAM;
    const u32 type = vm_read32(listType + 0x8);
    if (type > CELL_USERINFO_LISTTYPE_NOCURRENT)
        return (s32)CELL_USERINFO_ERROR_PARAM;
    return select_user("SelectUser_ListType", type == CELL_USERINFO_LISTTYPE_NOCURRENT, funcSelect, userdata);
}

s32 cellUserInfoSelectUser_SetList(u32 setList, u32 funcSelect, u32 container, u32 userdata)
{
    (void)container;
    if (!setList || !funcSelect)
        return (s32)CELL_USERINFO_ERROR_PARAM;
    const u32 n = vm_read32(setList + 0x8), list = vm_read32(setList + 0xC);
    if (n > CELL_USERINFO_USER_MAX || !list)
        return (s32)CELL_USERINFO_ERROR_PARAM;
    int found = 0;
    for (u32 i = 0; i < n; i++)
        found |= vm_read32(list + i * 4) == EMU_USER_ID;
    return select_user("SelectUser_SetList", !found, funcSelect, userdata);
}

s32 cellUserInfoEnableOverlay(s32 enable)
{
    printf("[cellUserInfo] EnableOverlay(%d)\n", enable);
    /* No-op in recomp -- no system overlay */
    return CELL_OK;
}

s32 cellUserInfoGetHomeDir(u32 id, char* homePath, u32 homePathSize)
{
    printf("[cellUserInfo] GetHomeDir(id=%u)\n", id);

    if (!homePath || homePathSize == 0)
        return (s32)CELL_USERINFO_ERROR_PARAM;
    homePath = GUEST_PTR(homePath, char*);

    if (id != EMU_USER_ID)
        return (s32)CELL_USERINFO_ERROR_NOUSER;

    strncpy(homePath, EMU_HOME_DIR, homePathSize - 1);
    homePath[homePathSize - 1] = '\0';

    return CELL_OK;
}
