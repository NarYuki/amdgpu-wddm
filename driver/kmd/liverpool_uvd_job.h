// SPDX-License-Identifier: MIT
// PlayStation 4 "Liverpool": one UVD decode job as user mode hands it to the KMD (D3DKMTEscape, magic
// LVP_UVD_ESCAPE_MAGIC). Buffers are the caller's own memory; each command names a buffer and an offset in it, and
// goes to the VCPU as GPCOM DATA0/DATA1/CMD (amdgpu_uvd's command numbers: 0 message, 1 DPB, 2 target, 3 feedback,
// 0x100 bitstream, 0x204 IT scaling table, 0x206 context buffer). Shared by the KMD and the user-mode side.
#pragma once

#define LVP_UVD_ESCAPE_MAGIC  0x50445655u     // 'UVDP'
#define LVP_UVD_JOB_VERSION   2u
#define LVP_UVD_MAX_BUFFERS   8u
#define LVP_UVD_MAX_COMMANDS  12u
#define LVP_UVD_JOB_IN_RING   1u          // test only: commands in the ring instead of an indirect buffer
#define LVP_UVD_JOB_TRAP      2u          // test only: the trap command after the fence
#define LVP_UVD_JOB_PROCESS_VM 4u         // Buffer[].Address are GPU VAs of the caller's context (escape hContext): the
                                          // job runs at VMID 15 under that context's root page table, nothing is
                                          // locked or patched; the VCPU writes the fence to FenceVa, which the KMD
                                          // reads through FenceCpu (the caller's CPU mapping of the same dword)
#define LVP_UVD_CMD_ENGINE_KICK 0xFFFF0001u  // not a GPCOM command: UVD_ENGINE_CNTL = 1, the end of a decode (ac_uvd_dec.c)

typedef struct _LVP_UVD_BUFFER {
    unsigned long long Address;     // user virtual address
    unsigned int Bytes;
    unsigned int Reserved;
} LVP_UVD_BUFFER;

typedef struct _LVP_UVD_COMMAND {
    unsigned int Cmd;
    unsigned int Buffer;
    unsigned int Offset;
    unsigned int Reserved;
} LVP_UVD_COMMAND;

typedef struct _LVP_UVD_JOB {
    unsigned int Magic;             // LVP_UVD_ESCAPE_MAGIC
    unsigned int Version;
    unsigned int BufferCount;
    unsigned int CommandCount;
    unsigned int TimeoutMs;         // 0: 1000
    int Status;                     // out: NTSTATUS of the job
    unsigned int Fence;             // out
    unsigned int Microseconds;      // out: submit to fence
    unsigned int Flags;             // LVP_UVD_JOB_*
    unsigned int Reserved;
    unsigned long long FenceVa;     // LVP_UVD_JOB_PROCESS_VM: GPU VA of a dword the VCPU writes the sequence to
    unsigned long long FenceCpu;    // and the caller's CPU address of that dword
    LVP_UVD_BUFFER Buffer[LVP_UVD_MAX_BUFFERS];
    LVP_UVD_COMMAND Command[LVP_UVD_MAX_COMMANDS];
} LVP_UVD_JOB;

#ifdef _NTDDK_
NTSTATUS LiverpoolUvdEscape(_Inout_ LVP_UVD_JOB* Job, ULONGLONG ContextRoot);
#endif
