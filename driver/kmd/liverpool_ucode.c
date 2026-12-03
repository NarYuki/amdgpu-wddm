// SPDX-License-Identifier: MIT
// Liverpool (PS4) chip layer of the ps4gpu port. Derived in part from the MIT-licensed Linux amdgpu driver
// (Copyright Advanced Micro Devices, Inc.); usable outside the PolyForm-NC tree it is compiled into.
// PlayStation 4 "Liverpool", stage 1: the firmware files.
//
// Eight files of the standard amdgpu layout (amdgpu_ucode.h: a common header, then a version 1.0 header of the
// kind): liverpool_pfp, _me, _ce, _mec, _mec2, _rlc, _sdma and _sdma1 .bin. They are AMD's, they are not part of
// this source tree or of its patch, and the INF installs them next to the driver image. They are read from there
// and from nowhere else: the directory handle is the one the operating system gave this image in DriverEntry
// (psp.c PspDriverInit, IoGetDriverDirectory), so no path is built and no other location is tried.
//
// Every file is validated (liverpool_pure.h LvpFwParse) before a word of any of them is written anywhere. The MEC
// images are read and validated with the rest so that a package without them is refused here, but stage 1 does
// not load them: the compute micro engines stay halted until stage 2 sets up their queues.
#include "bc250kmd.h"
#include "liverpool_hw.h"

static NTSTATUS FwReadFile(HANDLE Directory, _In_z_ const char* Name, _Out_ LVP_FW* Fw, ULONG MaxBytes)
{
    WCHAR path[32];
    UNICODE_STRING unicode;
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK io;
    FILE_STANDARD_INFORMATION info;
    FILE_ATTRIBUTE_TAG_INFORMATION tag;
    HANDLE file = NULL;
    NTSTATUS status;
    ULONG i;

    RtlZeroMemory(Fw, sizeof(*Fw));
    RtlZeroMemory(&info, sizeof(info));
    for (i = 0; Name[i] != 0 && i + 1 < RTL_NUMBER_OF(path); i++) path[i] = (WCHAR)Name[i];
    path[i] = 0;
    RtlInitUnicodeString(&unicode, path);
    InitializeObjectAttributes(&attributes, &unicode, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE | OBJ_DONT_REPARSE,
                               Directory, NULL);
    status = ZwCreateFile(&file, FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE, &attributes, &io, NULL,
                          FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ, FILE_OPEN,
                          FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE | FILE_OPEN_REPARSE_POINT, NULL, 0);
    if (!NT_SUCCESS(status)) return status;
    status = ZwQueryInformationFile(file, &io, &tag, sizeof(tag), FileAttributeTagInformation);
    if (NT_SUCCESS(status) && (tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) status = STATUS_REPARSE_POINT_ENCOUNTERED;
    if (NT_SUCCESS(status)) status = ZwQueryInformationFile(file, &io, &info, sizeof(info), FileStandardInformation);
    if (NT_SUCCESS(status) && (info.EndOfFile.QuadPart <= 0 || info.EndOfFile.QuadPart > MaxBytes))
        status = STATUS_FILE_TOO_LARGE;
    if (NT_SUCCESS(status)) {
        Fw->Data = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, (SIZE_T)info.EndOfFile.QuadPart, LVP_TAG);
        if (Fw->Data == NULL) status = STATUS_INSUFFICIENT_RESOURCES;
    }
    if (NT_SUCCESS(status)) {
        status = ZwReadFile(file, NULL, NULL, NULL, &io, Fw->Data, (ULONG)info.EndOfFile.QuadPart, NULL, NULL);
        if (NT_SUCCESS(status) && io.Information != (ULONG_PTR)info.EndOfFile.QuadPart) status = STATUS_END_OF_FILE;
    }
    ZwClose(file);
    if (NT_SUCCESS(status)) Fw->Bytes = (ULONG)info.EndOfFile.QuadPart;
    else if (Fw->Data != NULL) { ExFreePoolWithTag(Fw->Data, LVP_TAG); Fw->Data = NULL; }
    return status;
}

void LvpUcodeFree(_Inout_ LVP_HW* Hw)
{
    ULONG i;
    for (i = 0; i < LVP_FW_COUNT; i++) {
        if (Hw->Fw[i].Data != NULL) ExFreePoolWithTag(Hw->Fw[i].Data, LVP_TAG);
        RtlZeroMemory(&Hw->Fw[i], sizeof(Hw->Fw[i]));
    }
    Hw->FwLoaded = FALSE;
}

NTSTATUS LvpUcodeLoad(_Inout_ LVP_HW* Hw)
{
    const HANDLE directory = PspFirmwareDirectory();
    NTSTATUS status = STATUS_SUCCESS;
    ULONG i;

    if (Hw->FwLoaded) return STATUS_SUCCESS;
    if (directory == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
    for (i = 0; i < LVP_FW_COUNT && NT_SUCCESS(status); i++) {
        LVP_FW* fw = &Hw->Fw[i];
        int check;
        status = FwReadFile(directory, LvpFwName(i), fw, LVP_FW_MAX_BYTES);
        if (!NT_SUCCESS(status)) {
            GuardLog("liverpool: ucode: FAIL %s not read 0x%08X", LvpFwName(i), (ULONG)status);
            break;
        }
        check = LvpFwParse(fw->Data, fw->Bytes, LvpFwKind(i), &fw->Info);
        if (check != 0) {
            GuardLog("liverpool: ucode: FAIL %s is not a valid image (%lu bytes, check %d)", LvpFwName(i), fw->Bytes, check);
            status = STATUS_INVALID_IMAGE_FORMAT;
            break;
        }
        GuardLog("liverpool: ucode: %s %lu bytes, version %lu feature %lu ip %lu.%lu, %lu words at %lu, jt %lu+%lu",
                 LvpFwName(i), fw->Bytes, fw->Info.Version, fw->Info.Feature, fw->Info.IpMajor, fw->Info.IpMinor,
                 fw->Info.Words, fw->Info.Offset, fw->Info.JtOffset, fw->Info.JtSize);
    }
    if (!NT_SUCCESS(status)) {
        LvpUcodeFree(Hw);
        return status;
    }
    Hw->FwLoaded = TRUE;
    return STATUS_SUCCESS;
}

void LvpUcodeWrite(_In_ LVP_HW* Hw, _In_ const LVP_FW* Fw, ULONG AddrReg, ULONG DataReg)
{
    const UCHAR* word = Fw->Data + Fw->Info.Offset;
    ULONG i;

    LvpWrite(Hw, AddrReg, 0);
    for (i = 0; i < Fw->Info.Words; i++, word += 4) LvpWrite(Hw, DataReg, LvpLe32(word));
    LvpWrite(Hw, AddrReg, Fw->Info.Version);
}

// A firmware file of this directory by name, outside the eight of stage 1 (the video decoder's, liverpool_uvd.c).
NTSTATUS LvpFwReadNamed(_In_z_ const char* Name, _Out_ LVP_FW* Fw)
{
    const HANDLE directory = PspFirmwareDirectory();
    if (directory == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
    return FwReadFile(directory, Name, Fw, 0x100000u);   // the video decoder's image is 307 KiB
}

void LvpFwRelease(_Inout_ LVP_FW* Fw)
{
    if (Fw->Data != NULL) ExFreePoolWithTag(Fw->Data, LVP_TAG);
    RtlZeroMemory(Fw, sizeof(*Fw));
}
