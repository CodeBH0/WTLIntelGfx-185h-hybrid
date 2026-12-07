/*
 * XeGfxSafe.c - Standalone OpenCore UEFI tool to disable XeGfx for a single boot.
 *
 * Appends `-xegfxoff` to Apple NVRAM `boot-args` (7C436110-AB2A-4BBB-A880-FE41995C9F82)
 * without touching NullMoth's `-nvoff` or `nullmoth-remove`. Because OpenCore's
 * NVRAM.Delete clears `boot-args` on the next cold boot, the disable applies only
 * to the immediately selected macOS start.
 */

#include <stddef.h>
#include <stdint.h>

typedef uint16_t CHAR16;
typedef uint64_t UINTN;
typedef uint64_t EFI_STATUS;
typedef void *EFI_HANDLE;
typedef void *EFI_EVENT;

#define EFI_SUCCESS             0ULL
#define EFI_ERROR_BIT           (1ULL << 63)
#define EFI_NOT_FOUND           (EFI_ERROR_BIT | 14ULL)
#define EFI_BUFFER_TOO_SMALL    (EFI_ERROR_BIT | 5ULL)

#define EVT_TIMER               0x80000000U
#define TPL_APPLICATION         4ULL
#define TIMER_RELATIVE          2U

#define EFI_VAR_NON_VOLATILE    0x00000001U
#define EFI_VAR_BOOTSERVICE     0x00000002U
#define EFI_VAR_RUNTIME         0x00000004U
#define EFI_VAR_DEFAULT_ATTR    (EFI_VAR_NON_VOLATILE | EFI_VAR_BOOTSERVICE | EFI_VAR_RUNTIME)

typedef struct {
    uint32_t Data1;
    uint16_t Data2;
    uint16_t Data3;
    uint8_t  Data4[8];
} EFI_GUID;

typedef struct {
    uint64_t Signature;
    uint32_t Revision;
    uint32_t HeaderSize;
    uint32_t CRC32;
    uint32_t Reserved;
} EFI_TABLE_HEADER;

typedef struct {
    uint16_t ScanCode;
    CHAR16   UnicodeChar;
} EFI_INPUT_KEY;

typedef struct _EFI_SIMPLE_TEXT_INPUT_PROTOCOL EFI_SIMPLE_TEXT_INPUT_PROTOCOL;
struct _EFI_SIMPLE_TEXT_INPUT_PROTOCOL {
    EFI_STATUS (*Reset)(EFI_SIMPLE_TEXT_INPUT_PROTOCOL *This, uint8_t ExtendedVerification);
    EFI_STATUS (*ReadKeyStroke)(EFI_SIMPLE_TEXT_INPUT_PROTOCOL *This, EFI_INPUT_KEY *Key);
    EFI_EVENT  WaitForKey;
};

typedef struct _EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL;
struct _EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL {
    EFI_STATUS (*Reset)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *This, uint8_t ExtendedVerification);
    EFI_STATUS (*OutputString)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *This, const CHAR16 *String);
};

typedef struct {
    EFI_TABLE_HEADER Hdr;
    void *GetTime;
    void *SetTime;
    void *GetWakeupTime;
    void *SetWakeupTime;
    void *SetVirtualAddressMap;
    void *ConvertPointer;
    EFI_STATUS (*GetVariable)(const CHAR16 *VariableName, const EFI_GUID *VendorGuid,
                              uint32_t *Attributes, UINTN *DataSize, void *Data);
    void *GetNextVariableName;
    EFI_STATUS (*SetVariable)(const CHAR16 *VariableName, const EFI_GUID *VendorGuid,
                              uint32_t Attributes, UINTN DataSize, const void *Data);
} EFI_RUNTIME_SERVICES;

typedef struct {
    EFI_TABLE_HEADER Hdr;
    void *RaiseTPL;
    void *RestoreTPL;
    void *AllocatePages;
    void *FreePages;
    void *GetMemoryMap;
    void *AllocatePool;
    void *FreePool;
    EFI_STATUS (*CreateEvent)(uint32_t Type, UINTN NotifyTpl, void *NotifyFunction,
                              void *NotifyContext, EFI_EVENT *Event);
    EFI_STATUS (*SetTimer)(EFI_EVENT Event, uint32_t Type, uint64_t TriggerTime);
    EFI_STATUS (*WaitForEvent)(UINTN NumberOfEvents, EFI_EVENT *Event, UINTN *Index);
    void *SignalEvent;
    EFI_STATUS (*CloseEvent)(EFI_EVENT Event);
} EFI_BOOT_SERVICES;

typedef struct {
    EFI_TABLE_HEADER                 Hdr;
    CHAR16                           *FirmwareVendor;
    uint32_t                         FirmwareRevision;
    EFI_HANDLE                       ConsoleInHandle;
    EFI_SIMPLE_TEXT_INPUT_PROTOCOL   *ConIn;
    EFI_HANDLE                       ConsoleOutHandle;
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *ConOut;
    EFI_HANDLE                       StandardErrorHandle;
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *StdErr;
    EFI_RUNTIME_SERVICES             *RuntimeServices;
    EFI_BOOT_SERVICES                *BootServices;
} EFI_SYSTEM_TABLE;

_Static_assert(offsetof(EFI_SYSTEM_TABLE, ConIn) == 48, "ConIn offset");
_Static_assert(offsetof(EFI_SYSTEM_TABLE, ConOut) == 64, "ConOut offset");
_Static_assert(offsetof(EFI_SYSTEM_TABLE, RuntimeServices) == 88, "RuntimeServices offset");
_Static_assert(offsetof(EFI_SYSTEM_TABLE, BootServices) == 96, "BootServices offset");
_Static_assert(offsetof(EFI_RUNTIME_SERVICES, GetVariable) == 72, "GetVariable offset");
_Static_assert(offsetof(EFI_RUNTIME_SERVICES, SetVariable) == 88, "SetVariable offset");
_Static_assert(offsetof(EFI_BOOT_SERVICES, CreateEvent) == 80, "CreateEvent offset");
_Static_assert(offsetof(EFI_BOOT_SERVICES, SetTimer) == 88, "SetTimer offset");
_Static_assert(offsetof(EFI_BOOT_SERVICES, WaitForEvent) == 96, "WaitForEvent offset");
_Static_assert(offsetof(EFI_BOOT_SERVICES, CloseEvent) == 112, "CloseEvent offset");

static const EFI_GUID gAppleBootGuid = {
    0x7C436110U, 0xAB2AU, 0x4BBBU,
    { 0xA8, 0x80, 0xFE, 0x41, 0x99, 0x5C, 0x9F, 0x82 }
};

static const CHAR16 gBootArgsName[] = u"boot-args";
static const char gFlag[] = "-xegfxoff";

static void puts16(EFI_SYSTEM_TABLE *st, const CHAR16 *s)
{
    if (st && st->ConOut && st->ConOut->OutputString)
        st->ConOut->OutputString(st->ConOut, s);
}

static int is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static int has_token(const char *buf, UINTN len, const char *tok, UINTN tok_len)
{
    UINTN i = 0;
    while (i < len) {
        while (i < len && is_space(buf[i]))
            i++;
        UINTN start = i;
        while (i < len && !is_space(buf[i]))
            i++;
        if (i - start == tok_len) {
            UINTN j = 0;
            while (j < tok_len && buf[start + j] == tok[j])
                j++;
            if (j == tok_len)
                return 1;
        }
    }
    return 0;
}

/* Wait up to `seconds` for a keypress; returns 1 if key read, 0 on timeout/error. */
static int wait_key_timeout(EFI_SYSTEM_TABLE *st, uint64_t seconds, EFI_INPUT_KEY *key)
{
    if (!st || !st->ConIn || !st->BootServices)
        return 0;
    EFI_EVENT timer = NULL;
    EFI_STATUS rc = st->BootServices->CreateEvent(EVT_TIMER, TPL_APPLICATION, NULL, NULL, &timer);
    if (rc != EFI_SUCCESS) {
        UINTN idx = 0;
        EFI_EVENT ev = st->ConIn->WaitForKey;
        if (st->BootServices->WaitForEvent(1, &ev, &idx) != EFI_SUCCESS)
            return 0;
        return st->ConIn->ReadKeyStroke(st->ConIn, key) == EFI_SUCCESS;
    }
    st->BootServices->SetTimer(timer, TIMER_RELATIVE, seconds * 10000000ULL);
    EFI_EVENT events[2] = { st->ConIn->WaitForKey, timer };
    UINTN idx = 1;
    rc = st->BootServices->WaitForEvent(2, events, &idx);
    st->BootServices->CloseEvent(timer);
    if (rc != EFI_SUCCESS || idx != 0)
        return 0;
    return st->ConIn->ReadKeyStroke(st->ConIn, key) == EFI_SUCCESS;
}

static void pause_return(EFI_SYSTEM_TABLE *st, uint64_t seconds)
{
    EFI_INPUT_KEY dummy;
    puts16(st, u"\r\n  Press any key to return to the boot picker...\r\n");
    wait_key_timeout(st, seconds, &dummy);
}

EFI_STATUS efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable)
{
    (void)ImageHandle;
    if (!SystemTable || !SystemTable->RuntimeServices || !SystemTable->ConIn || !SystemTable->ConOut)
        return EFI_SUCCESS;

    /* Flush any pending keypress from the OpenCore picker Enter key. */
    SystemTable->ConIn->Reset(SystemTable->ConIn, 0);

    puts16(SystemTable, u"\r\n");
    puts16(SystemTable, u"  XeGfx: start macOS once without Intel GPU Metal?\r\n");
    puts16(SystemTable, u"  Press Y, then choose your macOS disk (or Recovery). Metal acceleration is back at the start after that.\r\n");
    puts16(SystemTable, u"  Any other key, or waiting 60 seconds, changes nothing.\r\n");

    EFI_INPUT_KEY key;
    if (!wait_key_timeout(SystemTable, 60, &key) || (key.UnicodeChar != u'y' && key.UnicodeChar != u'Y')) {
        puts16(SystemTable, u"\r\n  XeGfx: no changes made.\r\n");
        pause_return(SystemTable, 3);
        return EFI_SUCCESS;
    }

    char buf[1024];
    UINTN size = sizeof(buf) - 16;
    uint32_t attr = EFI_VAR_DEFAULT_ATTR;
    EFI_STATUS rc = SystemTable->RuntimeServices->GetVariable(
        gBootArgsName, &gAppleBootGuid, &attr, &size, buf);

    if (rc == EFI_NOT_FOUND) {
        size = 0;
        attr = EFI_VAR_DEFAULT_ATTR;
    } else if (rc != EFI_SUCCESS) {
        puts16(SystemTable, u"\r\n  XeGfx: could not read boot-args from NVRAM.\r\n");
        pause_return(SystemTable, 10);
        return EFI_SUCCESS;
    }

    /* Strip trailing NULs or whitespace while remembering if NUL-terminated. */
    while (size > 0 && (buf[size - 1] == '\0' || is_space(buf[size - 1])))
        size--;

    const UINTN flag_len = sizeof(gFlag) - 1;
    if (has_token(buf, size, gFlag, flag_len)) {
        puts16(SystemTable, u"\r\n  XeGfx: the next macOS start already has Intel GPU Metal off (-xegfxoff).\r\n");
        puts16(SystemTable, u"  Choose your macOS disk or Recovery now.\r\n");
        pause_return(SystemTable, 5);
        return EFI_SUCCESS;
    }

    if (size + 1 + flag_len + 1 > sizeof(buf)) {
        puts16(SystemTable, u"\r\n  XeGfx: boot-args is too long to append -xegfxoff.\r\n");
        pause_return(SystemTable, 10);
        return EFI_SUCCESS;
    }

    if (size > 0)
        buf[size++] = ' ';
    for (UINTN i = 0; i < flag_len; i++)
        buf[size++] = gFlag[i];

    if (attr == 0)
        attr = EFI_VAR_DEFAULT_ATTR;
    attr |= (EFI_VAR_BOOTSERVICE | EFI_VAR_RUNTIME);

    rc = SystemTable->RuntimeServices->SetVariable(
        gBootArgsName, &gAppleBootGuid, attr, size, buf);
    if (rc != EFI_SUCCESS) {
        puts16(SystemTable, u"\r\n  XeGfx: could not write boot-args to NVRAM.\r\n");
        pause_return(SystemTable, 10);
        return EFI_SUCCESS;
    }

    /* Read back to confirm the firmware retained the update. */
    char verify[1024];
    UINTN vsize = sizeof(verify);
    uint32_t vattr = 0;
    rc = SystemTable->RuntimeServices->GetVariable(
        gBootArgsName, &gAppleBootGuid, &vattr, &vsize, verify);
    while (vsize > 0 && verify[vsize - 1] == '\0')
        vsize--;
    if (rc != EFI_SUCCESS || !has_token(verify, vsize, gFlag, flag_len)) {
        puts16(SystemTable, u"\r\n  XeGfx: the firmware did not keep the change.\r\n");
        pause_return(SystemTable, 10);
        return EFI_SUCCESS;
    }

    puts16(SystemTable, u"\r\n  XeGfx: Intel GPU Metal is off for this start only (-xegfxoff).\r\n");
    puts16(SystemTable, u"  Choose your macOS disk or Recovery now. Restarting brings Metal acceleration back.\r\n");
    pause_return(SystemTable, 5);
    return EFI_SUCCESS;
}
