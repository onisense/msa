/*
 * ps3recomp - cellUserInfo HLE
 *
 * User account information: user list, user stats, selection.
 */

#ifndef PS3RECOMP_CELL_USERINFO_H
#define PS3RECOMP_CELL_USERINFO_H

#include "ps3emu/ps3types.h"
#include "ps3emu/error_codes.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------------------
 * Constants
 * -----------------------------------------------------------------------*/

#define CELL_USERINFO_USER_MAX              16
#define CELL_USERINFO_USERNAME_SIZE         64
#define CELL_USERINFO_HOME_PATH_SIZE        128

/* User IDs */
#define CELL_USERINFO_CURRENT_USER_ID       0   /* CELL_SYSUTIL_USERID_CURRENT */
#define CELL_USERINFO_DEFAULT_USER_ID       1

/* What a selection callback gets as its result, besides the errors below */
#define CELL_USERINFO_RET_OK                0
#define CELL_USERINFO_RET_CANCEL            1

/* Error codes (as in RPCS3; MotorStorm Apocalypse compares with ..302 and ..304) */
#define CELL_USERINFO_ERROR_BASE            0x8002C300
#define CELL_USERINFO_ERROR_BUSY            (CELL_USERINFO_ERROR_BASE | 0x01)
#define CELL_USERINFO_ERROR_INTERNAL        (CELL_USERINFO_ERROR_BASE | 0x02)
#define CELL_USERINFO_ERROR_PARAM           (CELL_USERINFO_ERROR_BASE | 0x03)
#define CELL_USERINFO_ERROR_NOUSER          (CELL_USERINFO_ERROR_BASE | 0x04)

/* User selection types */
#define CELL_USERINFO_LISTTYPE_ALL          0
#define CELL_USERINFO_LISTTYPE_NOCURRENT    1

/* ---------------------------------------------------------------------------
 * Structures
 * -----------------------------------------------------------------------*/

/* User stat -- REAL SDK layout: id + name ONLY (68 bytes). homeDir is NOT a
 * member (it is returned by cellUserInfoGetHomeDir into a caller buffer).
 * The old homeDir[128] member made sizeof()=196 while guests allocate ~80B
 * on their STACK for this: GetStat's memset/strncpy then overflowed the
 * caller's frame, wiping the PPC CR save slot (nonvolatile cr2-4) -- in LBP
 * this silently broke the bringup init-walker's control flow so the
 * Video/RenderTargets/GfxMemPools init nodes never ran. */
typedef struct CellUserInfoUserStat {
    u32  id;
    char name[CELL_USERINFO_USERNAME_SIZE];
} CellUserInfoUserStat;

/* User list */
typedef struct CellUserInfoUserList {
    u32 userId[CELL_USERINFO_USER_MAX];
} CellUserInfoUserList;

/* Arguments of the two selection windows, big-endian in guest memory:
 *   CellUserInfoTypeSet  +0x0 char* title, +0x4 u32 focus, +0x8 u32 type, +0xC void* reserved
 *   CellUserInfoListSet  +0x0 char* title, +0x4 u32 focus, +0x8 u32 fixedListNum,
 *                        +0xC CellUserInfoUserList* fixedList, +0x10 void* reserved
 * The callback is void (*)(s32 result, CellUserInfoUserStat* selectedUser, void* userdata). */

/* ---------------------------------------------------------------------------
 * Functions (pointers are guest addresses)
 * -----------------------------------------------------------------------*/

s32 cellUserInfoGetStat(u32 id, CellUserInfoUserStat* stat);
s32 cellUserInfoGetList(u32* listNum, CellUserInfoUserList* list, u32* currentUser);
s32 cellUserInfoSelectUser_ListType(u32 listType, u32 funcSelect, u32 container, u32 userdata);
s32 cellUserInfoSelectUser_SetList(u32 setList, u32 funcSelect, u32 container, u32 userdata);
s32 cellUserInfoEnableOverlay(s32 enable);
s32 cellUserInfoGetHomeDir(u32 id, char* homePath, u32 homePathSize);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_CELL_USERINFO_H */
