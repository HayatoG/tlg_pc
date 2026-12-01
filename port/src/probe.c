/* Minimal x86-64 native loader experiment. Not a PS4 emulator or game port. */
#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include <time.h>
#include <cpuid.h>
#include "renderer_guard.h"
#include "format_guard.h"
#include "runtime.h"
#include "cpu_check.h"
#include "isa_rewrite.h"
#include "gpu/tlggpu.h"
#include "gpu/shim/tlg_memory_op_diag.h"
#if !defined(__x86_64__) || !defined(__GNUC__)
#error This prototype requires x86-64 GCC or Clang (including MinGW).
#endif
#ifdef _WIN32
#include <windows.h>
#include <signal.h>
#else
#include <sys/mman.h>
#include <malloc.h>
#include <unistd.h>
#include <signal.h>
#include <ucontext.h>
#include <fcntl.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#endif

typedef struct { uint64_t address, size, flags; } Segment;
typedef struct { uint64_t target, kind, value, addend; } Reloc;
static char (*names)[128];
static uint64_t import_count;
static unsigned char *image;
static size_t page_size;
static uint64_t *renderer_guard_skips;
static uint64_t *format_guard_skips;
static void renderer_guard_report(void) {
    if (renderer_guard_skips)
        fprintf(stderr,"Renderer guard: %llu invalid results skipped\n",
                (unsigned long long)__atomic_load_n(renderer_guard_skips,__ATOMIC_RELAXED));
    if (format_guard_skips)
        fprintf(stderr,"Format guard: %llu zero-byte formats rejected\n",
                (unsigned long long)__atomic_load_n(format_guard_skips,__ATOMIC_RELAXED));
}
#ifdef _WIN32
/* Opt-in progress reports keep diagnostics available even when a bounded test is terminated. */
static DWORD WINAPI renderer_guard_monitor(void *unused) {
    (void)unused;
    for (;;) { Sleep(10000); renderer_guard_report(); fflush(stderr); }
}
#endif
typedef struct { uint64_t base, size, init, tls_address, tls_memsz, tls_filesz, tls_module; } LinkedModule;
static LinkedModule modules[16];
static uint64_t module_count;
static int entered_game;
static int gpu_enabled;
#ifdef _WIN32
static int fault_site_diag;
#endif
static unsigned cpu_missing_sets; /* CPU_SET_* the host lacks; the guest code needs them rewritten */
static IsaTable *isa_table; /* rewritten sites (--isa-rewrite); the fault handlers and the report read it */
#ifndef _WIN32
static uintptr_t guest_code_end; /* end of the image and its stub areas (emulation, red zone); TLG_CLOBBER_RED_ZONE */
#endif
static void isa_report_hook(void) { isa_rewrite_report(isa_table, stdout); }
int vulkan_smoke(void);

static void fail(const char *message) { fprintf(stderr, "ERROR: %s\n", message); exit(1); }
static uint64_t read64(FILE *f) {
    unsigned char b[8];
    if (fread(b, 1, 8, f) != 8) fail("truncated boot file");
    uint64_t n = 0;
    for (int i = 7; i >= 0; --i) n = (n << 8) | b[i];
    return n;
}
static size_t round_page(size_t size) { return (size + page_size - 1) & ~(page_size - 1); }
static void *allocate(size_t size) {
    void *low=runtime_low_map(size,PROT_READ|PROT_WRITE);
    if (low) return low;
#ifdef _WIN32
    void *p = VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!p) fail("VirtualAlloc failed");
#else
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) fail("mmap failed");
#endif
    return p;
}
static void protect(void *p, size_t size, unsigned flags) {
#ifdef _WIN32
    DWORD old, mode = PAGE_NOACCESS;
    if (flags & 1) mode = (flags & 2) ? PAGE_EXECUTE_READWRITE : PAGE_EXECUTE_READ;
    else if (flags & 2) mode = PAGE_READWRITE;
    else if (flags & 4) mode = PAGE_READONLY;
    if (!VirtualProtect(p, size, mode, &old)) fail("VirtualProtect failed");
    FlushInstructionCache(GetCurrentProcess(), p, size);
#else
    int mode = ((flags & 4) ? PROT_READ : 0) | ((flags & 2) ? PROT_WRITE : 0) | ((flags & 1) ? PROT_EXEC : 0);
    if (mprotect(p, size, mode)) fail("mprotect failed");
#endif
}
static ABI __attribute__((noreturn)) void unresolved(uint32_t id, uintptr_t argument) {
    if (id >= import_count) fail("bad import trap index");
    printf("STOP: first unsupported PS4 import: %s (index %u)\n", names[id], id);
    printf("API: %s\n", runtime_import_name(names[id]));
    printf("Caller return offset: 0x%" PRIxPTR "; first argument: 0x%" PRIxPTR "\n",
           (uintptr_t)__builtin_return_address(0) - (uintptr_t)image, argument);
    uintptr_t caller=(uintptr_t)__builtin_return_address(0)-(uintptr_t)image;
    for (uint64_t m=0;m<module_count;++m)
        if (caller>=modules[m].base && caller-modules[m].base<modules[m].size)
            printf("Caller in linked module %" PRIu64 " (%s): +0x%" PRIxPTR "\n",m,m==0 ? "libc.prx" : "system module",caller-modules[m].base);
    runtime_report();
    puts(entered_game ? "Original guest entry instructions executed; game initialization is incomplete." :
                        "Native libc initialization is incomplete; game entry has not run.");
    fflush(NULL);
    _exit(20); /* no destructors: GPU, audio and guest threads are still running */
}
/* TLG_IMPORT_TRACE=<n>: each import the host runtime resolves goes through a stub that logs the
 * call (name, first four integer arguments, caller offset) for its first n calls, then jumps to
 * the implementation. Shows which system call precedes a guest fault during bring-up. */
static unsigned char *trace_stubs;
static uintptr_t *trace_made;
static uint32_t *trace_counts, trace_limit;
#define TRACE_STUB_SIZE 192
static ABI void trace_import(uint32_t index, const uint64_t *regs) {
    /* regs: rax, r9, r8, rcx, rdx, rsi, rdi, return address */
    if (__atomic_fetch_add(&trace_counts[index], 1, __ATOMIC_RELAXED) >= trace_limit) return;
    fprintf(stderr, "IMPORT %s(%#" PRIx64 ", %#" PRIx64 ", %#" PRIx64 ", %#" PRIx64 ") from +%#" PRIxPTR "\n",
            runtime_import_name(names[index]), regs[6], regs[5], regs[4], regs[3], (uintptr_t)regs[7] - (uintptr_t)image);
}
static uintptr_t trace_stub(uint64_t index, uintptr_t target) {
    if (trace_made[index]) return trace_made[index];
    unsigned char *t = trace_stubs + index * TRACE_STUB_SIZE, *p = t;
    static const unsigned char save[] = {0x57,0x56,0x52,0x51,0x41,0x50,0x41,0x51,0x50, 0x48,0x81,0xec,0x80,0,0,0};
    memcpy(p, save, sizeof(save)); p += sizeof(save);
    for (int x = 0; x < 8; ++x) { unsigned char m[] = {0xf3,0x0f,0x7f,(unsigned char)(0x44|(x<<3)),0x24,(unsigned char)(x*16)}; memcpy(p, m, 6); p += 6; }
    uint32_t id = (uint32_t)index;
    *p++ = 0xbf; memcpy(p, &id, 4); p += 4;
    static const unsigned char lea[] = {0x48,0x8d,0xb4,0x24,0x80,0,0,0};
    memcpy(p, lea, sizeof(lea)); p += sizeof(lea);
    uintptr_t logger = (uintptr_t)trace_import;
    *p++ = 0x48; *p++ = 0xb8; memcpy(p, &logger, 8); p += 8;
    *p++ = 0xff; *p++ = 0xd0;
    for (int x = 0; x < 8; ++x) { unsigned char m[] = {0xf3,0x0f,0x6f,(unsigned char)(0x44|(x<<3)),0x24,(unsigned char)(x*16)}; memcpy(p, m, 6); p += 6; }
    static const unsigned char restore[] = {0x48,0x81,0xc4,0x80,0,0,0, 0x58,0x41,0x59,0x41,0x58,0x59,0x5a,0x5e,0x5f};
    memcpy(p, restore, sizeof(restore)); p += sizeof(restore);
    *p++ = 0x49; *p++ = 0xbb; memcpy(p, &target, 8); p += 8;
    *p++ = 0x41; *p++ = 0xff; *p++ = 0xe3;
    if (p - t > TRACE_STUB_SIZE) fail("trace stub too large");
    return trace_made[index] = (uintptr_t)t;
}
#ifndef _WIN32
/* enter_on_stack(entry, arg0, arg1, stack_top): call entry(arg0,arg1) on a new stack. */
void enter_on_stack(void *entry, void *arg0, void *arg1, void *top);
__asm__(".text\n.globl enter_on_stack\nenter_on_stack:\n"
        " push %rbp\n mov %rsp,%rbp\n and $-16,%rcx\n mov %rcx,%rsp\n"
        " mov %rdi,%rax\n mov %rsi,%rdi\n mov %rdx,%rsi\n call *%rax\n"
        " mov %rbp,%rsp\n pop %rbp\n ret\n");
#endif
static ABI void guest_exit(void) { puts("Runtime: process finalizer callback reached"); }
#ifdef _WIN32
static void describe_address(char *out, size_t size, uintptr_t address) {
    HMODULE module=NULL;
    char name[MAX_PATH]="?";
    int site=isa_table ? isa_rewrite_site_of_stub(isa_table,address) : -1;
    uint64_t rz_site=0;
    int rz=isa_red_zone_site_of_stub(isa_table,address,&rz_site);
    if (site>=0 || (image && address-(uintptr_t)image<0x20000000)) {
        int n=snprintf(out,size,"guest offset 0x%" PRIxPTR,address-(uintptr_t)image);
        if (site>=0 && n>=0 && (size_t)n<size)
            snprintf(out+n,size-n," While emulating site 0x%" PRIx64 " (%s)",isa_table->sites[site].offset,isa_kind_name(isa_table->sites[site].kind));
        else if (rz && n>=0 && (size_t)n<size)
            snprintf(out+n,size-n," (red-zone stub of 0x%" PRIx64 ")",rz_site);
        return;
    }
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,(LPCSTR)address,&module) && module) {
        GetModuleFileNameA(module,name,sizeof(name));
        const char *base=strrchr(name,'\\');
        snprintf(out,size,"%s+0x%" PRIxPTR,base ? base+1 : name,address-(uintptr_t)module);
        return;
    }
    snprintf(out,size,"%p",(void *)address);
}
static int fatal_reported;
static LONG fatal_exception(EXCEPTION_POINTERS *info) {
    if (__atomic_exchange_n(&fatal_reported,1,__ATOMIC_ACQ_REL)) { Sleep(INFINITE); }
    const EXCEPTION_RECORD *record=info->ExceptionRecord;
    const CONTEXT *c=info->ContextRecord;
    char where[MAX_PATH+64];
    describe_address(where,sizeof(where),(uintptr_t)c->Rip);
    if (record->ExceptionCode==EXCEPTION_ACCESS_VIOLATION && record->NumberParameters>=2)
        fprintf(stderr,"Fault: %s access to %p at %s (thread %lu)\n",
                record->ExceptionInformation[0]==1 ? "write" : record->ExceptionInformation[0]==8 ? "execute" : "read",
                (void *)record->ExceptionInformation[1],where,GetCurrentThreadId());
    else
        fprintf(stderr,"Fault: exception 0x%08lx at %s (thread %lu)\n",record->ExceptionCode,where,GetCurrentThreadId());
    fprintf(stderr,"  rax=%016llx rbx=%016llx rcx=%016llx rdx=%016llx\n  rsi=%016llx rdi=%016llx rbp=%016llx rsp=%016llx\n",
            c->Rax,c->Rbx,c->Rcx,c->Rdx,c->Rsi,c->Rdi,c->Rbp,c->Rsp);
    /* The resource-upload crash has a non-null but invalid second argument. Capture
     * the caller's saved renderer and slot without dereferencing untrusted pointers. */
    if (getenv("TLG_RENDER_FAULT_DIAG") && image &&
        (c->Rip-(uintptr_t)image==0x1479ddd || c->Rip-(uintptr_t)image==0x1479c52)) {
        uintptr_t renderer=0, object=0, resource=0;
        SIZE_T got=0;
        HANDLE self=GetCurrentProcess();
        int ok;
        if (c->Rip-(uintptr_t)image==0x1479c52) {
            renderer=(uintptr_t)c->R14;
            ok=1;
        } else {
            ok=ReadProcessMemory(self,(void *)(uintptr_t)(c->Rbp-0x10),&renderer,sizeof(renderer),&got) && got==sizeof(renderer);
        }
        if (ok && c->R15<32)
            ok=ReadProcessMemory(self,(void *)(renderer+0x2098+c->R15*8),&object,sizeof(object),&got) && got==sizeof(object);
        else ok=0;
        if (ok && object)
            ok=ReadProcessMemory(self,(void *)(object+0x30),&resource,sizeof(resource),&got) && got==sizeof(resource);
        fprintf(stderr,"Resource fault: renderer=%p slot=%llu object=%p resource=%p readable=%d\n",
                (void *)renderer,c->R15,(void *)object,(void *)resource,ok);
    }
    /* Optional, narrowly scoped snapshot for the renderer's null-object failure. Reads are
     * guarded because this runs after an exception and the guest may already be inconsistent. */
    if (getenv("TLG_RENDER_FAULT_DIAG") && image && c->Rip-(uintptr_t)image==0x2719aa) {
        uintptr_t frame[2]={0}, saved_r12=0, table_ref=0, table=0, object=0, item_count=0;
        uint32_t item[2]={0}, table_count=0; SIZE_T got=0;
        HANDLE self=GetCurrentProcess();
        int ok=ReadProcessMemory(self,(void *)(uintptr_t)c->Rbp,frame,sizeof(frame),&got) && got==sizeof(frame);
        ok=ok && ReadProcessMemory(self,(void *)(uintptr_t)(c->Rbp-0x20),&saved_r12,sizeof(saved_r12),&got) && got==sizeof(saved_r12);
        ok=ok && ReadProcessMemory(self,(void *)(saved_r12+c->R14+0x80),item,sizeof(item),&got) && got==sizeof(item);
        ok=ok && ReadProcessMemory(self,(void *)(frame[0]-0x520),&table_ref,sizeof(table_ref),&got) && got==sizeof(table_ref);
        ok=ok && ReadProcessMemory(self,(void *)table_ref,&table,sizeof(table),&got) && got==sizeof(table);
        ok=ok && ReadProcessMemory(self,(void *)(table_ref+8),&table_count,sizeof(table_count),&got) && got==sizeof(table_count);
        ok=ok && ReadProcessMemory(self,(void *)(frame[0]-0x5e8),&item_count,sizeof(item_count),&got) && got==sizeof(item_count);
        ok=ok && ReadProcessMemory(self,(void *)(table+8*(item[0]>>16)),&object,sizeof(object),&got) && got==sizeof(object);
        fprintf(stderr,"  renderer diagnostic: valid=%d r12=%016llx r14=%016llx caller_rbp=%016llx item=%08x,%08x item_number=%llu item_count=%llu table_ref=%p table=%p table_count=%u index=%u object=%p\n",
                ok,(unsigned long long)saved_r12,c->R14,(unsigned long long)frame[0],item[0],item[1],(unsigned long long)(c->R14/144),
                (unsigned long long)item_count,(void *)table_ref,(void *)table,table_count,item[0]>>16,(void *)object);
    }
    if (getenv("TLG_RENDER_FAULT_DIAG") && image && c->Rip-(uintptr_t)image==0x149a1a0) {
        uint32_t format_index=0, descriptor[4]={0}, size_bytes=0; SIZE_T got=0;
        HANDLE self=GetCurrentProcess();
        int ok=ReadProcessMemory(self,(void *)(uintptr_t)(c->Rbx+0x40),&format_index,sizeof format_index,&got) && got==sizeof format_index;
        ok=ok && ReadProcessMemory(self,(void *)(uintptr_t)(c->R12+0x60),descriptor,sizeof descriptor,&got) && got==sizeof descriptor;
        ok=ok && ReadProcessMemory(self,(void *)(uintptr_t)(c->R12+0x180),&size_bytes,sizeof size_bytes,&got) && got==sizeof size_bytes;
        fprintf(stderr,"  resource diagnostic: valid=%d format_index=%u format_bits=%u format_word=%08llx size=%u descriptor=%08x,%08x,%08x,%08x r12=%016llx r15=%016llx\n",
                ok,format_index,(unsigned)(c->R11 & 255),c->R10,size_bytes,descriptor[0],descriptor[1],descriptor[2],descriptor[3],c->R12,c->R15);
    }
    renderer_guard_report();
    if (gpu_enabled) tlggpu_dump_guest_writes(info);
    /* rbp chain (guest and host code keep frame pointers). */
    uintptr_t rbp=(uintptr_t)c->Rbp;
    for (int depth=0; depth<24 && rbp; ++depth) {
        uintptr_t frame[2];
        SIZE_T got=0;
        if (!ReadProcessMemory(GetCurrentProcess(),(void *)rbp,frame,sizeof(frame),&got) || got!=sizeof(frame) || frame[0]<=rbp) break;
        describe_address(where,sizeof(where),frame[1]);
        fprintf(stderr,"  #%d %s\n",depth,where);
        rbp=frame[0];
    }
    if (isa_table) isa_rewrite_report(isa_table,stderr);
    fflush(NULL);
    TerminateProcess(GetCurrentProcess(),3);
    return EXCEPTION_CONTINUE_SEARCH;
}
/* CONTEXT <-> IsaRegs (gpr in x86 numbering). */
static void isa_context_regs(CONTEXT *c, IsaRegs *regs, int to_context) {
    DWORD64 *g[16]={&c->Rax,&c->Rcx,&c->Rdx,&c->Rbx,&c->Rsp,&c->Rbp,&c->Rsi,&c->Rdi,
                    &c->R8,&c->R9,&c->R10,&c->R11,&c->R12,&c->R13,&c->R14,&c->R15};
    for (int i=0;i<16;++i) { if (to_context) *g[i]=regs->gpr[i]; else regs->gpr[i]=*g[i]; }
    if (to_context) c->EFlags=(DWORD)regs->rflags; else regs->rflags=c->EFlags;
}
static LONG CALLBACK vectored_fault(EXCEPTION_POINTERS *info) {
    const EXCEPTION_RECORD *record=info->ExceptionRecord;
    DWORD code=record->ExceptionCode;
    if (code==EXCEPTION_BREAKPOINT && isa_table) {
        /* An int3 ISA site: emulated here; any other breakpoint goes on to the report below. */
        IsaRegs regs;
        uintptr_t rip;
        isa_context_regs(info->ContextRecord,&regs,0);
        if (isa_rewrite_trap(isa_table,(uintptr_t)record->ExceptionAddress,&regs,
                             &info->ContextRecord->FltSave.XmmRegisters[0],&rip)) {
            isa_context_regs(info->ContextRecord,&regs,1);
            info->ContextRecord->Rip=(DWORD64)rip;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    if (code==EXCEPTION_ACCESS_VIOLATION && record->NumberParameters>=2) {
        if (runtime_fault_recover) {
            /* A speculative guest memory read (GPU draw preparation, shader capture) faulted: the
             * thread resumes in tlg_longjmp, outside the exception dispatcher, back at its
             * recovery point. This comes before the GPU page tracking, as on Linux: with precise
             * readbacks the page may be read-protected because the GPU wrote it, and its readback
             * waits on the GPU thread, which can be waiting on this worker (a shared lock on the
             * pipeline cache): the freeze "inside GPU page fault handler" of #37, #43, #96. */
            unsigned long long *buffer=*runtime_fault_recover;
            runtime_fault_recover=NULL;
            CONTEXT *c=info->ContextRecord;
            c->Rsp=((c->Rsp-128)&~(DWORD64)15)-40;
            c->Rcx=(DWORD64)(uintptr_t)buffer;
            c->Rdx=1;
            c->Rip=(DWORD64)(uintptr_t)tlg_longjmp;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        /* GPU page tracking (write-protected guest pages). */
        if (gpu_enabled) {
            uintptr_t previous=0, previous_target=0;
            if (fault_site_diag && record->ExceptionInformation[0]==1) {
                uintptr_t rip=(uintptr_t)info->ContextRecord->Rip;
                uintptr_t site=image && rip-(uintptr_t)image<0x20000000 ? rip-(uintptr_t)image+1 : UINTPTR_MAX;
                previous=tlg_fault_site_enter(site);
                previous_target=tlg_fault_target_enter((uintptr_t)info->ContextRecord->Rax);
            }
            int handled=tlggpu_handle_fault(info,(void *)record->ExceptionInformation[1]);
            if (fault_site_diag && record->ExceptionInformation[0]==1) {
                tlg_fault_target_leave(previous_target);
                tlg_fault_site_leave(previous);
            }
            if (handled) return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    if (code==EXCEPTION_ACCESS_VIOLATION || code==EXCEPTION_ILLEGAL_INSTRUCTION || code==EXCEPTION_PRIV_INSTRUCTION ||
        code==EXCEPTION_STACK_OVERFLOW || code==EXCEPTION_INT_DIVIDE_BY_ZERO || code==EXCEPTION_DATATYPE_MISALIGNMENT) {
        /* Faults in guest code, the loader or the runtime end the process with a report; drivers
         * and system libraries may handle their own exceptions. */
        uintptr_t rip=(uintptr_t)info->ContextRecord->Rip;
        HMODULE self=GetModuleHandleA(NULL), module=NULL;
        int ours=(image && rip-(uintptr_t)image<0x20000000) ||
                 (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,(LPCSTR)rip,&module) && module==self) ||
                 !module;
        if (ours) return fatal_exception(info);
    }
    /* TLG_STRICT_HANDLES=1: a closed or invalid handle used anywhere is reported (diagnostics). */
    if (code==0xC0000008 /* STATUS_INVALID_HANDLE */) return fatal_exception(info);
    return EXCEPTION_CONTINUE_SEARCH;
}
static LONG WINAPI unhandled_fault(EXCEPTION_POINTERS *info) { return fatal_exception(info); }
/* abort() does not reach the unhandled-exception filter: the CRT ends the process itself. Without
 * this the log keeps whatever was still in its buffer and the report has no cause at all, which is
 * how an uncaught C++ exception or a failed assert looked. */
static void fatal_abort(int sig) {
    (void)sig;
    if (!__atomic_exchange_n(&fatal_reported,1,__ATOMIC_ACQ_REL))
        fprintf(stderr,"Fault: abort() called (thread %lu)\n",GetCurrentThreadId());
    fflush(NULL);
    TerminateProcess(GetCurrentProcess(),3);
}
/* Guest code reads its TCB with `mov reg, gs:[0]` (link_*.py rewrote fs:[0]); on Windows
 * the displacement becomes the TEB TLS slot that holds the guest TCB (runtime_thread.c). */
uint32_t runtime_thread_tcb_offset(void);
static uint64_t patch_tcb_loads(const Segment *segments, uint64_t count) {
    /* gs, REX.W (48/4c), 8b, ModRM mod=00 rm=100 (any register), SIB 25, disp32 0. */
    static const unsigned char zero[4]={0};
    uint32_t displacement=runtime_thread_tcb_offset();
    uint64_t patched=0;
    for (uint64_t s=0;s<count;++s) {
        if (!(segments[s].flags&1) || segments[s].size<9) continue;
        unsigned char *at=image+segments[s].address, *end=at+segments[s].size-9;
        for (; at<=end; ++at)
            if (at[0]==0x65 && (at[1]==0x48 || at[1]==0x4c) && at[2]==0x8b && (at[3]&0xc7)==0x04 && at[4]==0x25 &&
                !memcmp(at+5,zero,4)) { memcpy(at+5,&displacement,4); ++patched; at+=8; }
    }
    return patched;
}
#endif
#ifndef _WIN32
/* ucontext gregs of IsaRegs.gpr (x86 numbering). */
static const int isa_gregs[16]={REG_RAX,REG_RCX,REG_RDX,REG_RBX,REG_RSP,REG_RBP,REG_RSI,REG_RDI,
                                REG_R8,REG_R9,REG_R10,REG_R11,REG_R12,REG_R13,REG_R14,REG_R15};
/* TLG_CLOBBER_RED_ZONE=<bytes> (test, Linux): after each guest fault the handler resolved (GPU page
 * tracking, int3 ISA sites), zero that many bytes below the interrupted rsp, as Windows' exception
 * dispatch overwrites them: reproduces the Windows-only corruption here ("1" = the 128-byte red
 * zone). Over 128 bytes the handler needs an alternate signal stack (the kernel's frame starts 128
 * bytes below rsp): each guest thread gets one; elsewhere the clobber stays at 128. The first
 * distinct guest RIPs are logged. */
static unsigned clobber_red_zone;
static void clobber_thread_init(void) {
    if (clobber_red_zone <= 128) return;
    stack_t ss = {0};
    ss.ss_size = 256 * 1024;
    ss.ss_sp = mmap(NULL, ss.ss_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ss.ss_sp != MAP_FAILED) sigaltstack(&ss, NULL);
}
static void clobber_below(ucontext_t *uc) {
    uintptr_t rip = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP], rsp = (uintptr_t)uc->uc_mcontext.gregs[REG_RSP];
    if (!clobber_red_zone || rip < (uintptr_t)image || rip >= guest_code_end) return;
    unsigned bytes = clobber_red_zone;
    stack_t current;
    if (bytes > 128 && (sigaltstack(NULL, &current) || !(current.ss_flags & SS_ONSTACK))) bytes = 128;
    memset((void *)(rsp - bytes), 0, bytes);
    static uintptr_t seen[32];
    static unsigned seen_count;
    for (unsigned i = 0; i < seen_count && i < 32; ++i) if (seen[i] == rip) return;
    unsigned slot = __atomic_fetch_add(&seen_count, 1, __ATOMIC_RELAXED);
    if (slot >= 32) return;
    seen[slot] = rip;
    char line[96];
    uint64_t site = 0;
    int in_stub = isa_red_zone_site_of_stub(isa_table, rip, &site);
    int n = snprintf(line, sizeof line, "Test: red zone clobbered (%u bytes) at guest offset 0x%lx%s%lx\n", bytes,
                     (unsigned long)(rip - (uintptr_t)image), in_stub ? ", red-zone stub of 0x" : "", in_stub ? (unsigned long)site : 0ul);
    if (!in_stub) n = snprintf(line, sizeof line, "Test: red zone clobbered (%u bytes) at guest offset 0x%lx\n", bytes,
                               (unsigned long)(rip - (uintptr_t)image));
    if (n > 0) { ssize_t written_ = write(2, line, (size_t)n); (void)written_; }
}
static void fault(int sig, siginfo_t *info, void *context) {
    if (sig == SIGTRAP && isa_table) {
        /* An int3 ISA site (RIP is past the CC byte); any other trap ends in the report below. */
        greg_t *g = ((ucontext_t *)context)->uc_mcontext.gregs;
        IsaRegs regs;
        uintptr_t rip;
        for (int i = 0; i < 16; ++i) regs.gpr[i] = (uint64_t)g[isa_gregs[i]];
        regs.rflags = (uint64_t)g[REG_EFL];
        /* XMM0-15 of the signal frame (FXSAVE layout at 160): an SSE4A site changes one of them,
         * and the kernel restores them on return. */
        unsigned char *fpu = (unsigned char *)((ucontext_t *)context)->uc_mcontext.fpregs;
        if (isa_rewrite_trap(isa_table, (uintptr_t)g[REG_RIP] - 1, &regs, fpu ? fpu + 160 : NULL, &rip)) {
            /* XSAVE frame (FP_XSTATE_MAGIC1): XSTATE_BV bit 1 (SSE) set, or XRSTOR would reset the
             * XMM registers instead of loading the changed ones. XSAVE wrote their real values. */
            uint32_t magic;
            if (fpu && (memcpy(&magic, fpu + 464, 4), magic == 0x46505853u)) fpu[512] |= 2;
            for (int i = 0; i < 16; ++i) g[isa_gregs[i]] = (greg_t)regs.gpr[i];
            g[REG_EFL] = (greg_t)regs.rflags;
            g[REG_RIP] = (greg_t)rip;
            clobber_below(context);
            return;
        }
    }
    /* A speculative guest memory read (GPU draw-preparation workers) failed: resume its recovery
     * point before any readback. With precise readbacks the page may be read-protected because
     * the GPU wrote it; flushing it from a GPU worker waits on that worker's own pipeline
     * (deadlock), while giving up leaves the draw to the GPU thread, which reads it safely. */
    if ((sig == SIGSEGV || sig == SIGBUS) && runtime_fault_recover) {
        sigjmp_buf *recover = runtime_fault_recover;
        runtime_fault_recover = NULL;
        sigset_t unblock;
        sigemptyset(&unblock);
        sigaddset(&unblock, sig);
        pthread_sigmask(SIG_UNBLOCK, &unblock, NULL);
        siglongjmp(*recover, 1);
    }
    /* GPU page tracking (write-protected guest pages) is resolved next. */
    if (gpu_enabled && sig == SIGSEGV && tlggpu_handle_fault(context, info->si_addr)) {
        clobber_below(context);
        return;
    }
    /* The process is terminating: dladdr/snprintf are acceptable here. */
    ucontext_t *uc = context;
    uintptr_t rip = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
    char line[512];
    Dl_info where;
    int site = isa_table ? isa_rewrite_site_of_stub(isa_table, rip) : -1;
    char emulating[64] = "";
    uint64_t rz_site = 0;
    if (site >= 0)
        snprintf(emulating, sizeof(emulating), " While emulating site 0x%" PRIx64 " (%s)",
                 isa_table->sites[site].offset, isa_kind_name(isa_table->sites[site].kind));
    else if (isa_red_zone_site_of_stub(isa_table, rip, &rz_site))
        snprintf(emulating, sizeof(emulating), " (red-zone stub of 0x%" PRIx64 ")", rz_site);
    if (site >= 0 || rip - (uintptr_t)image < 0x10000000)
        snprintf(line, sizeof(line), "Guest fault (signal %d) at guest offset 0x%lx, address %p%s\n",
                 sig, (unsigned long)(rip - (uintptr_t)image), info->si_addr, emulating);
    else if (dladdr((void *)rip, &where) && where.dli_fname)
        snprintf(line, sizeof(line), "Host fault (signal %d) in %s+0x%lx (%s), address %p\n", sig, where.dli_fname,
                 (unsigned long)(rip - (uintptr_t)where.dli_fbase), where.dli_sname ? where.dli_sname : "?", info->si_addr);
    else
        snprintf(line, sizeof(line), "Fault (signal %d) at RIP %p, address %p\n", sig, (void *)rip, info->si_addr);
    { ssize_t written_=write(2, line, strlen(line)); (void)written_; }
    renderer_guard_report();
    if (gpu_enabled) tlggpu_dump_guest_writes(context);
    /* Engine ASSERT (int 0x41): the formatted "file(line): func() ASSERT(cond)" message sits in a
     * stack buffer of the asserting frame; its logger may be null, so print it from here. */
    if (rip - (uintptr_t)image < 0x10000000) {
        unsigned char op[2] = {0};
        struct iovec lo = {op, 2}, ro = {(void *)rip, 2};
        if (process_vm_readv(getpid(), &lo, 1, &ro, 1, 0) == 2 && op[0] == 0xcd && op[1] == 0x41) {
            static char stack[0x4000];
            uintptr_t rsp = (uintptr_t)uc->uc_mcontext.gregs[REG_RSP];
            struct iovec ls = {stack, sizeof(stack) - 1}, rs = {(void *)rsp, sizeof(stack) - 1};
            ssize_t got = process_vm_readv(getpid(), &ls, 1, &rs, 1, 0);
            for (ssize_t i = 0; got > 0 && i + 8 < got; ++i) {
                if (!memcmp(stack + i, "D:\\trico", 8) || !memcmp(stack + i, "C:\\", 3)) {
                    stack[got] = 0;
                    const char *msg = stack + i;
                    if (strstr(msg, "ASSERT")) {
                        snprintf(line, sizeof(line), "  engine assert: %.400s\n", msg);
                        ssize_t written_=write(2, line, strlen(line)); (void)written_;
                        break;
                    }
                }
            }
        }
    }
    /* Guest call chain: the eboot keeps frame pointers, so follow rbp (reads cannot fault). */
    if (rip - (uintptr_t)image < 0x10000000) {
        uintptr_t rbp = (uintptr_t)uc->uc_mcontext.gregs[REG_RBP];
        static const char *regs[] = {"rax","rbx","rcx","rdx","rsi","rdi","rbp","rsp"};
        const int ids[] = {REG_RAX,REG_RBX,REG_RCX,REG_RDX,REG_RSI,REG_RDI,REG_RBP,REG_RSP};
        for (int r = 0; r < 8; ++r) {
            snprintf(line, sizeof(line), "  %s=%016llx%s", regs[r], (unsigned long long)uc->uc_mcontext.gregs[ids[r]], r == 3 || r == 7 ? "\n" : " ");
            ssize_t written_=write(2, line, strlen(line)); (void)written_;
        }
        for (int depth = 0; depth < 24 && rbp; ++depth) {
            uintptr_t frame[2];
            struct iovec local = {frame, sizeof(frame)}, remote = {(void *)rbp, sizeof(frame)};
            if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) != (ssize_t)sizeof(frame) || frame[0] <= rbp) break;
            if (frame[1] - (uintptr_t)image < 0x10000000)
                snprintf(line, sizeof(line), "  guest #%d return 0x%lx\n", depth, (unsigned long)(frame[1] - (uintptr_t)image));
            else
                snprintf(line, sizeof(line), "  guest #%d return %p (host)\n", depth, (void *)frame[1]);
            ssize_t written_=write(2, line, strlen(line)); (void)written_;
            rbp = frame[0];
        }
    }
    /* Host call chain (frames with unwind info; guest frames end it). */
    void *frames[32];
    int depth = backtrace(frames, 32);
    for (int i = 2; i < depth; ++i) {
        if (dladdr(frames[i], &where) && where.dli_fname)
            snprintf(line, sizeof(line), "  #%d %s+0x%lx (%s)\n", i, where.dli_fname,
                     (unsigned long)((uintptr_t)frames[i] - (uintptr_t)where.dli_fbase), where.dli_sname ? where.dli_sname : "?");
        else
            snprintf(line, sizeof(line), "  #%d %p\n", i, frames[i]);
        ssize_t written_=write(2, line, strlen(line)); (void)written_;
    }
    if (isa_table) { isa_rewrite_report(isa_table, stderr); fflush(stderr); }
    fflush(NULL);   /* the log tail is the crash report: never leave it in a buffer */
    _exit(128 + sig);
}
#endif
#ifndef _WIN32
/* Watchdog: dump RIP and the rbp frame chain of every thread (guest offsets
 * when inside the image). Reads use process_vm_readv so bad frames cannot fault. */
static uintptr_t exe_base;
static void write_hex(char *out, uint64_t v) {
    const char digits[] = "0123456789abcdef";
    for (int i = 0; i < 16; ++i) out[i] = digits[(v >> (60 - i * 4)) & 15];
}
static void dump_frames(ucontext_t *uc) {
    char line[] = "  tid=0000000000000000 rip=0000000000000000 image-relative=0000000000000000 host-relative=0000000000000000\n";
    uintptr_t rip=(uintptr_t)uc->uc_mcontext.gregs[REG_RIP], rbp=(uintptr_t)uc->uc_mcontext.gregs[REG_RBP];
    uint64_t tid=(uint64_t)gettid();
    /* First argument register: the lock address when a thread waits on a futex. */
    char arg[]="  tid=0000000000000000 rdi=0000000000000000\n";
    write_hex(arg+6,tid); write_hex(arg+27,(uint64_t)uc->uc_mcontext.gregs[REG_RDI]);
    { ssize_t written_=write(2,arg,sizeof(arg)-1); (void)written_; }
    {   /* Thread name (the process is terminating: stdio-free reads are enough). */
        char path[64], name[32]={0};
        snprintf(path,sizeof(path),"/proc/self/task/%lu/comm",(unsigned long)tid);
        int fd=open(path,O_RDONLY);
        if (fd>=0) { ssize_t got=read(fd,name,sizeof(name)-1); (void)got; close(fd); }
        char head[96]; snprintf(head,sizeof(head),"  tid=%lu name=%s",(unsigned long)tid,name[0] ? name : "?\n");
        { ssize_t written_=write(2,head,strlen(head)); (void)written_; }
    }
    for (int depth=0; depth<24; ++depth) {
        write_hex(line+6,tid); write_hex(line+27,rip); write_hex(line+59,rip-(uintptr_t)image); write_hex(line+90,rip-exe_base);
        { ssize_t written_=write(2,line,sizeof(line)-1); (void)written_; }
        Dl_info where;
        if (rip-(uintptr_t)image>=0x10000000 && dladdr((void *)rip,&where) && where.dli_fname) {
            char sym[320];
            const char *file=strrchr(where.dli_fname,'/');
            snprintf(sym,sizeof(sym),"      = %s+0x%lx (%s)\n",file ? file+1 : where.dli_fname,
                     (unsigned long)(rip-(uintptr_t)where.dli_fbase),where.dli_sname ? where.dli_sname : "?");
            ssize_t written_=write(2,sym,strlen(sym)); (void)written_;
        }
        uintptr_t frame[2];
        struct iovec local={frame,sizeof(frame)}, remote={(void *)rbp,sizeof(frame)};
        if (!rbp || process_vm_readv(getpid(),&local,1,&remote,1,0)!=(ssize_t)sizeof(frame)) break;
        if (frame[0]<=rbp) break;
        rbp=frame[0]; rip=frame[1];
    }
}
static void thread_dump(int sig, siginfo_t *info, void *context) { (void)sig; (void)info; dump_frames(context); }
static void dump_all_threads(void *context, const char *head) {
    { ssize_t written_=write(2,head,strlen(head)); (void)written_; }
    dump_frames(context);
    int dir=open("/proc/self/task",O_RDONLY|O_DIRECTORY);
    char buffer[4096];
    long n;
    pid_t self=gettid();
    while (dir>=0 && (n=syscall(SYS_getdents64,dir,buffer,sizeof(buffer)))>0)
        for (long at=0; at<n;) {
            struct { uint64_t ino; int64_t off; unsigned short reclen; unsigned char type; char name[]; } *d=(void *)(buffer+at);
            pid_t tid=(pid_t)strtol(d->name,NULL,10);
            if (tid>0 && tid!=self) { syscall(SYS_tgkill,getpid(),tid,SIGUSR2); usleep(20000); }
            at+=d->reclen;
        }
    if (dir>=0) close(dir);
    usleep(100000);
}
static void watchdog(int sig, siginfo_t *info, void *context) {
    (void)info;
    dump_all_threads(context, "STOP: watchdog timeout; thread stacks:\n");
    _exit(128 + sig);
}
/* kill -USR1 <pid>: dump every thread's stack into the log and keep running (diagnose hangs). */
static void dump_request(int sig, siginfo_t *info, void *context) {
    (void)sig; (void)info;
    dump_all_threads(context, "DUMP: thread stacks on request (SIGUSR1); the game keeps running\n");
    const char tail[]="DUMP: end\n";
    ssize_t written_=write(2,tail,sizeof(tail)-1); (void)written_;
}
#endif
/* param.sfo lookup: string or integer value of key, 0 when absent. */
static int sfo_value(const char *path, const char *key, char *text, size_t text_size, uint32_t *number) {
    FILE *f=fopen(path,"rb");
    if (!f) return 0;
    unsigned char data[65536];
    size_t n=fread(data,1,sizeof(data),f); fclose(f);
    if (n<20 || memcmp(data,"\0PSF",4)) return 0;
    uint32_t keys, values, count;
    memcpy(&keys,data+8,4); memcpy(&values,data+12,4); memcpy(&count,data+16,4);
    for (uint32_t i=0;i<count && 20+i*16+16<=n;++i) {
        const unsigned char *e=data+20+i*16;
        uint16_t key_offset, format; uint32_t length, offset;
        memcpy(&key_offset,e,2); memcpy(&format,e+2,2); memcpy(&length,e+4,4); memcpy(&offset,e+12,4);
        if (keys+key_offset>=n || values+offset+length>n || strcmp((const char *)data+keys+key_offset,key)) continue;
        if (format==0x0404 && number && length>=4) { memcpy(number,data+values+offset,4); return 1; }
        if (text && text_size) {
            size_t copy=length<text_size-1 ? length : text_size-1;
            memcpy(text,data+values+offset,copy); text[copy]=0;
        }
        return 1;
    }
    return 0;
}
static int mapped(Segment *segments, uint64_t count, uint64_t address, uint64_t bytes) {
    for (uint64_t i = 0; i < count; ++i)
        if (address >= segments[i].address && bytes <= segments[i].size &&
            address - segments[i].address <= segments[i].size - bytes) return 1;
    return 0;
}
/* HavokScript loadbuffer (0xe7e430, CUSA03745 v01.00): its three callers (file dofile,
 * loadstring, one more) go through the shim, which may log a chunk, append to it or swap it
 * for generated code (gpu/shim/tlg_lua.cpp). */
extern ABI int tlg_lua_load(void *L, void *options, const char *buffer, uint64_t size,
                            const char *name);
extern void tlg_lua_status(uintptr_t original);
static void install_lua_hook(Segment *segments, uint64_t count) {
    static const uint64_t calls[] = {0xd4fe8e, 0xe7e37f, 0xec24bc};
    const uint64_t target = 0xe7e430;
    for (unsigned i = 0; i < 3; ++i) {
        int32_t relative;
        if (!mapped(segments, count, calls[i], 5) || image[calls[i]] != 0xe8) goto mismatch;
        memcpy(&relative, image + calls[i] + 1, 4);
        if (calls[i] + 5 + (int64_t)relative != target) goto mismatch;
    }
    unsigned char *stub = allocate(page_size);
    static const unsigned char jump[] = {0x48,0xb8, 0,0,0,0,0,0,0,0, 0xff,0xe0}; /* movabs rax; jmp rax */
    memcpy(stub, jump, sizeof(jump));
    const uintptr_t helper = (uintptr_t)tlg_lua_load;
    memcpy(stub + 2, &helper, 8);
    int32_t displacements[3];
    for (unsigned i = 0; i < 3; ++i) {
        const int64_t delta = (int64_t)(uintptr_t)stub - (int64_t)(uintptr_t)(image + calls[i] + 5);
        if (delta < INT32_MIN || delta > INT32_MAX) {
            printf("Lua hook: unavailable (outside relative-call range)\n");
            return;
        }
        displacements[i] = (int32_t)delta;
    }
    protect(stub, page_size, 5);
    tlg_lua_status((uintptr_t)(image + target));
    for (unsigned i = 0; i < 3; ++i) memcpy(image + calls[i] + 1, &displacements[i], 4);
    printf("Lua hook: ready (3 loadbuffer calls)\n");
    return;
mismatch:
    printf("Lua hook: unavailable (code signature mismatch)\n");
}

#ifdef _WIN32
/* Bind guard (the load crash family, 2026-10-28; TLG_BIND_GUARD: 1 fix, the default; 2 log only;
 * 0 off). A job ({ptr, flags} entries at +0x88, count +0x90) binds what its entries borrow into
 * its effect (+0x38, vt 0x16f0150): entry flag bit 28 marks an entry changed, job flag bit 30
 * (+0x40) asks the render thread's consume (0xee5130) for a refresh, which re-borrows the marked
 * entries, clears each mark (0xee83d8) and then bit 30 (0xee83f3), both plain read-modify-writes.
 * The main thread's job update (0xe5f310) sets bit 30 first (0xe5f514), then re-inits wrappers
 * (0xe44a80, their node goes to a deferred delete) and marks their entries (0xe60d0b, 0xe60ecb).
 * A consume between the two refreshes too early and clears bit 30: the later mark stays with no
 * refresh asked, and the effect keeps the dropped node after it is freed. The Dispatch then binds
 * freed memory (path A, 0x1479c24), or CopyResource gets the stale node's resource (+0x2b0, path B:
 * "CopyResource Error ... ByteWidth is not same"). Before each consume this asks the refresh again
 * for a job with a mark and no bit 30 (check A). An effect that binds a node or wrapper none of its
 * entries resolves to while nothing is marked (check C: the mark itself was lost to the plain
 * writes) gets its borrowing entries marked first. The refresh only overwrites the effect's slots
 * and borrows each wrapper's current node (making one into the wrapper when missing), so an extra
 * refresh changes nothing; owned pairs (flag 0x100, new nodes on every mark) are never marked. */
typedef void (ABI *BindConsume)(void *context, void *packet);
static BindConsume bind_consume_next;
static unsigned bind_mode;
/* check A hits, check C hits, jobs checked, effects compared in full; detail lines */
static int64_t bind_counts[4], bind_shown[2], bind_lines;

static int bind_heap(uint64_t v, uint64_t n) { return v >= UINT64_C(0x1000000000) && v + n <= UINT64_C(0x1069800000) && !(v & 7); }
static uint64_t bind_q(uint64_t v) { return *(uint64_t *)(uintptr_t)v; }
static uint32_t bind_d(uint64_t v) { return *(uint32_t *)(uintptr_t)v; }
/* The wrapper an entry borrows from (the refresh's resolution by flags & 0xf00000); 0 for none,
 * 1 when a step is unreadable. */
static uint64_t bind_wrapper(uint64_t p, uint32_t flags) {
    if (!p) return 0;
    switch (flags & 0xf00000) {
    case 0x200000: {
        if (!bind_heap(p, 0x90)) return 1;
        const uint64_t q = bind_q(bind_q(p + 0x88) ? p + 0x88 : p + 0x80);
        if (!q) return 0;
        if (!bind_heap(q, 0x50)) return 1;
        p = bind_q(q + 0x48);
        break;
    }
    case 0x100000:
        if (!bind_heap(p, 0x50)) return 1;
        p = bind_q(p + 0x48);
        break;
    }
    return !p || bind_heap(p, 0x40) ? p : 1;
}
static int bind_in(const uint64_t *set, unsigned n, uint64_t v) {
    for (unsigned i = 0; i < n; ++i)
        if (set[i] == v) return 1;
    return 0;
}
static void bind_note(const char *what, uint64_t job, uint64_t table, int entry, unsigned slot, int index, uint64_t value) {
    if (__atomic_fetch_add(&bind_lines, 1, __ATOMIC_RELAXED) >= 50) return;
    const uint64_t p = entry >= 0 ? bind_q(table + 16 * entry) : 0;
    const uint32_t f = entry >= 0 ? bind_d(table + 16 * entry + 8) : 0;
    const uint64_t w = entry >= 0 ? bind_wrapper(p, f) : 0;
    printf("Bind guard: %s (%s): job %#" PRIx64 " vt +%#" PRIx64 " flags %#x dirty %#x", what,
           bind_mode == 1 ? "refresh asked" : "log only", job, bind_q(job) - (uint64_t)(uintptr_t)image,
           bind_d(job + 0x40), bind_heap(job, 0x460) ? *(unsigned char *)(uintptr_t)(job + 0x45c) : 0xffu);
    if (entry >= 0)
        printf(", entry %d flags %#x ptr %#" PRIx64 " wrapper %#" PRIx64 " node %#" PRIx64, entry, f, p, w,
               w > 1 ? bind_q(w + 0x38) : 0);
    if (slot && index >= 0) printf(", effect +%#x[%d] holds %#" PRIx64, slot, index, value);
    else if (slot) printf(", effect +%#x holds %#" PRIx64, slot, value);
    printf("\n");
}
/* Check C for one job: the effect slot that binds something none of the entries resolves to
 * (0 when every slot is current or the job cannot be read in full); *index gets the array element
 * (-1 for a field) and *value what it holds. */
static unsigned bind_stale(uint64_t eff, uint64_t table, uint32_t count, int *index, uint64_t *value) {
    uint64_t wrappers[64], nodes[64 + 128], sources[64 + 128];
    unsigned nw = 0, nn = 0, ns = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint64_t w = bind_wrapper(bind_q(table + 16 * i), bind_d(table + 16 * i + 8));
        if (w == 1) return 0;
        if (!w) continue;
        wrappers[nw++] = w;
        if (bind_q(w + 0x38)) nodes[nn++] = bind_q(w + 0x38);
    }
    const uint64_t owned = bind_q(eff + 0xf8);
    const uint32_t owned_count = bind_d(eff + 0x100);
    if (owned_count > 128 || (owned_count && !bind_heap(owned, 8 * owned_count))) return 0;
    for (uint32_t i = 0; i < owned_count; ++i)
        if (bind_q(owned + 8 * i)) nodes[nn++] = bind_q(owned + 8 * i);
    for (unsigned i = 0; i < nn; ++i)
        if (bind_heap(nodes[i], 0x28)) sources[ns++] = bind_q(nodes[i] + 0x20);
    /* {ptr, u32 count, u32 cap}: nodes at +0x48 +0x80 +0xb8 +0xd8, wrappers at +0x30 +0x68 +0xa0 */
    static const unsigned arrays[7] = {0x48, 0x80, 0xb8, 0xd8, 0x30, 0x68, 0xa0};
    for (unsigned a = 0; a < 7; ++a) {
        const uint64_t arr = bind_q(eff + arrays[a]);
        const uint32_t n = bind_d(eff + arrays[a] + 8);
        if (n > 256 || (n && !bind_heap(arr, 8 * n))) return 0;
        for (uint32_t i = 0; i < n; ++i) {
            const uint64_t v = bind_q(arr + 8 * i);
            if (v && !(a < 4 ? bind_in(nodes, nn, v) : bind_in(wrappers, nw, v))) {
                *index = (int)i;
                *value = v;
                return arrays[a];
            }
        }
    }
    static const unsigned fields[4] = {0x2c0, 0x2c8, 0x2b0, 0x2b8};   /* wrappers, then node sources */
    for (unsigned a = 0; a < 4; ++a) {
        const uint64_t v = bind_q(eff + fields[a]);
        if (v && !(a < 2 ? bind_in(wrappers, nw, v) : bind_in(sources, ns, v))) {
            *index = -1;
            *value = v;
            return fields[a];
        }
    }
    __atomic_fetch_add(&bind_counts[3], 1, __ATOMIC_RELAXED);
    return 0;
}
static void bind_guard_check(void *packet) {
    const unsigned char *link = *(unsigned char **)((unsigned char *)packet + 0x29e10);
    for (unsigned n = 0; link && n < 65536; ++n, link = *(unsigned char **)link) {
        const uint64_t job = *(uint64_t *)(link + 8);
        if (!bind_heap(job, 0x98)) continue;
        uint32_t *flags = (uint32_t *)(uintptr_t)(job + 0x40);
        const uint64_t eff = bind_q(job + 0x38), table = bind_q(job + 0x88);
        const uint32_t count = bind_d(job + 0x90);
        if (!eff || (__atomic_load_n(flags, __ATOMIC_RELAXED) & 0xc0000000) || !count || count > 64 ||
            !bind_heap(table, 16 * count))
            continue;
        __atomic_fetch_add(&bind_counts[2], 1, __ATOMIC_RELAXED);
        int marked = -1;
        for (uint32_t i = 0; i < count && marked < 0; ++i)
            if (bind_d(table + 16 * i + 8) & 0x10000000) marked = (int)i;
        if (marked >= 0) {   /* check A */
            bind_note("entry marked, no refresh asked", job, table, marked, 0, -1, 0);
            if (bind_mode == 1) __atomic_fetch_or(flags, 0x40000000, __ATOMIC_RELAXED);
            __atomic_fetch_add(&bind_counts[0], 1, __ATOMIC_RELAXED);
            continue;
        }
        uint64_t value = 0;
        int index = -1;
        const unsigned slot = bind_heap(eff, 0x2d8) && bind_q(eff) == (uint64_t)(uintptr_t)(image + 0x16f0150)
                              ? bind_stale(eff, table, count, &index, &value) : 0;
        if (!slot) continue;
        bind_note("effect binds a stale object, no entry marked", job, table, -1, slot, index, value);
        __atomic_fetch_add(&bind_counts[1], 1, __ATOMIC_RELAXED);
        if (bind_mode != 1) continue;
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t *f = (uint32_t *)(uintptr_t)(table + 16 * i + 8);
            const uint32_t now = *f;
            if (!(now & 0x100) && (now & 0xfe00) && bind_wrapper(bind_q(table + 16 * i), now) > 1)
                __atomic_fetch_or(f, 0x10000000, __ATOMIC_RELAXED);
        }
        __atomic_fetch_or(flags, 0x40000000, __ATOMIC_RELAXED);
    }
}
static ABI void bind_guard_consume(void *context, void *packet) {
    bind_guard_check(packet);
    bind_consume_next(context, packet);
    static uint64_t last;
    const uint64_t now = GetTickCount64();
    if (now - last < 10000) return;
    last = now;
    const int64_t a = __atomic_load_n(&bind_counts[0], __ATOMIC_RELAXED), c = __atomic_load_n(&bind_counts[1], __ATOMIC_RELAXED);
    if (bind_mode == 1 && a == bind_shown[0] && c == bind_shown[1]) return;   /* log only: every 10 s */
    bind_shown[0] = a;
    bind_shown[1] = c;
    printf("Bind guard: so far %" PRId64 " marked entries with no refresh asked, %" PRId64
           " stale bindings with no entry marked (%s); %" PRId64 " jobs checked, %" PRId64 " effects compared\n", a, c,
           bind_mode == 1 ? "refresh asked each time" : "log only", __atomic_load_n(&bind_counts[2], __ATOMIC_RELAXED),
           __atomic_load_n(&bind_counts[3], __ATOMIC_RELAXED));
}
static void install_bind_guard(Segment *segments, uint64_t count) {
    const char *mode = getenv("TLG_BIND_GUARD");
    bind_mode = mode ? (unsigned)strtoul(mode, NULL, 0) : 1;
    if (!bind_mode) return;
    /* the consume's refresh test and its bit 30 clear */
    static const unsigned char test[9] = {0x41,0x8b,0x46,0x40, 0xa9,0x00,0x00,0x00,0x40};
    static const unsigned char clear[13] = {0x41,0x8b,0x46,0x40, 0x25,0xff,0xff,0xff,0xbf, 0x41,0x89,0x46,0x40};
    const uint64_t call = 0xc577f4, consume = 0xee5130;
    int32_t relative;
    if (!mapped(segments, count, 0xee7814, sizeof(test)) || memcmp(image + 0xee7814, test, sizeof(test)) ||
        !mapped(segments, count, 0xee83f3, sizeof(clear)) || memcmp(image + 0xee83f3, clear, sizeof(clear)) ||
        !mapped(segments, count, call, 5) || image[call] != 0xe8)
        goto mismatch;
    memcpy(&relative, image + call + 1, 4);
    const uint64_t target = call + 5 + (int64_t)relative;   /* the consume, or another hook's stub */
    if (target != consume && mapped(segments, count, target, 1)) goto mismatch;
    unsigned char *stub = allocate(page_size);
    static const unsigned char jump[] = {0x48,0xb8, 0,0,0,0,0,0,0,0, 0xff,0xe0}; /* movabs rax; jmp rax */
    const uintptr_t hook = (uintptr_t)bind_guard_consume;
    memcpy(stub, jump, sizeof(jump));
    memcpy(stub + 2, &hook, 8);
    const int64_t delta = (int64_t)(uintptr_t)stub - (int64_t)(uintptr_t)(image + call + 5);
    if (delta < INT32_MIN || delta > INT32_MAX) {
        printf("Bind guard: unavailable (outside relative-call range)\n");
        return;
    }
    bind_consume_next = (BindConsume)((uintptr_t)image + target);
    protect(stub, page_size, 5);
    relative = (int32_t)delta;
    memcpy(image + call + 1, &relative, 4);
    printf("Bind guard: ready (%s)\n", bind_mode == 1 ? "fix" : "log only");
    return;
mismatch:
    printf("Bind guard: unavailable (code signature mismatch)\n");
}
#endif

/* Async result guard (#86; upstream HayatoG/tlg_pc #95 #103 #121 #131; TLG_ASYNC_GUARD: 1 fix,
 * the default; 0 off). The game's async-compute result reader (0xc4c570) walks result records
 * and takes each record's object from a pool table by an index stored in the record (bits 16+).
 * It checks the entry inside the pool (bounds, null, 0xdeadc0de) but not the pool itself: when
 * the results name a pool that is gone by the time they arrive (seen 10-15 s after a cutscene
 * ended), the table holds null and the spinlock take at 0x271980 / 0x2819c0 writes to
 * null + 0x24 / 0x44 (faults at 0x2719aa and 0x2819ea). The two lookups seen crashing get the
 * missing null test: such a record is skipped, as the game does for a stale entry.
 * TLG_ASYNC_GUARD=2 (test only) skips every record, to exercise the skip path.
 * In this port the first of the two lookups (0xc4cdc4) is the renderer guard's (renderer_guard.h,
 * which tests the index bound too): these guards are installed after it and leave that site to it.
 * Without it (TLG_RENDERER_GUARD=0) both are installed here.
 * #93: a scan of every pool-table lookup that feeds these two spinlocks found three more without
 * the null test: 0xc4d8a9 (same reader, fault at 0x2819ea from 0xc4d8c0) and 0xc4a3b5 / 0xc4afc5
 * in the twin reader 0xc49540. They are guarded the same way (see install_async_guard_more).
 * Root cause (results arriving long after their pool is freed) is tracked in #94. */
static const char *const async_guard_sites[5] = {"0xc4cdc4", "0xc4d62f", "0xc4d8a9", "0xc4a3b5", "0xc4afc5"};
static int64_t async_guard_skips[5];
static ABI void async_guard_note(uint64_t site) {
    if (site >= 5) return;
    const int64_t n = __atomic_add_fetch(&async_guard_skips[site], 1, __ATOMIC_RELAXED);
    if (n <= 5 || !(n & (n - 1))) {
        /* t = same steady clock as the GPU "Compute timing" lines (QPC on Windows). */
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        printf("Async guard: skipped a result for a missing pool (site %s, %" PRId64
               " so far, t=%.3f s)\n",
               async_guard_sites[site], n, ts.tv_sec + ts.tv_nsec / 1e9);
    }
}
static unsigned char *async_guard_abs(unsigned char *p, unsigned char reg_op, uint64_t value, unsigned char modrm) {
    *p++ = 0x48; *p++ = reg_op; memcpy(p, &value, 8); p += 8;   /* movabs rax|rdi, value */
    if (modrm) { *p++ = 0xff; *p++ = modrm; }                    /* call rax (d0) | jmp rax (e0) */
    return p;
}
static void install_async_guard(Segment *segments, uint64_t count) {
    const char *mode = getenv("TLG_ASYNC_GUARD");
    const unsigned long guard_mode = mode ? strtoul(mode, NULL, 0) : 1;
    if (!guard_mode) return;
    /* site 0: mov r13,[rcx+8*rax]; lea rdi,[r13+0x10]; call 0x271980 -> back at 0xc4cdd1, skip to 0xc4d30a
     * site 1: mov r12,[rax+8*rcx]; lea r14,[r12+0x30]; mov rdi,r14; call 0x2819c0 -> back at 0xc4d640,
     *         skip: xor ecx,ecx; inc r13d; to 0xc4d6ff */
    static const unsigned char expect0[13] = {0x4c,0x8b,0x2c,0xc1, 0x49,0x8d,0x7d,0x10, 0xe8,0xaf,0x4b,0x62,0xff};
    static const unsigned char expect1[17] = {0x4c,0x8b,0x24,0xc8, 0x4d,0x8d,0x74,0x24,0x30, 0x4c,0x89,0xf7, 0xe8,0x80,0x43,0x63,0xff};
    static const unsigned char head0[] = {0x4c,0x8b,0x2c,0xc1, 0x4d,0x85,0xed, 0x74,0x1c, 0x49,0x8d,0x7d,0x10};
    static const unsigned char head1[] = {0x4c,0x8b,0x24,0xc8, 0x4d,0x85,0xe4, 0x74,0x20, 0x4d,0x8d,0x74,0x24,0x30, 0x4c,0x89,0xf7};
    static const unsigned char skip1[] = {0x31,0xc9, 0x41,0xff,0xc5};
    const uint64_t at[2] = {0xc4cdc4, 0xc4d62f}, back[2] = {0xc4cdd1, 0xc4d640}, skip[2] = {0xc4d30a, 0xc4d6ff};
    const uint64_t lock[2] = {0x271980, 0x2819c0};
    const unsigned first = renderer_guard_skips ? 1 : 0;
    if ((!first && (!mapped(segments, count, at[0], sizeof(expect0)) || memcmp(image + at[0], expect0, sizeof(expect0)))) ||
        !mapped(segments, count, at[1], sizeof(expect1)) || memcmp(image + at[1], expect1, sizeof(expect1))) {
        printf("Async guard: unavailable (code signature mismatch)\n");
        return;
    }
    unsigned char *stub = allocate(page_size), *p = stub, *entry[2];
    for (unsigned i = first; i < 2; ++i) {
        entry[i] = p;
        if (i == 0) { memcpy(p, head0, sizeof(head0)); p += sizeof(head0); }
        else { memcpy(p, head1, sizeof(head1)); p += sizeof(head1); }
        if (guard_mode == 2) entry[i][7] = 0xeb;   /* jz -> jmp: skip all */
        unsigned char *taken = p;
        p = async_guard_abs(p, 0xb8, (uintptr_t)image + lock[i], 0xd0);
        p = async_guard_abs(p, 0xb8, (uintptr_t)image + back[i], 0xe0);
        if ((size_t)(p - taken) != (i == 0 ? 0x1c - 4u : 0x20 - 8u)) fail("async guard: stub layout");
        p = async_guard_abs(p, 0xbf, i, 0);                                /* rdi = site */
        p = async_guard_abs(p, 0xb8, (uintptr_t)async_guard_note, 0xd0);
        if (i == 1) { memcpy(p, skip1, sizeof(skip1)); p += sizeof(skip1); }
        p = async_guard_abs(p, 0xb8, (uintptr_t)image + skip[i], 0xe0);
    }
    int32_t relative[2];
    for (unsigned i = first; i < 2; ++i) {
        const int64_t delta = (int64_t)(uintptr_t)entry[i] - (int64_t)(uintptr_t)(image + at[i] + 5);
        if (delta < INT32_MIN || delta > INT32_MAX) {
            printf("Async guard: unavailable (outside relative-jump range)\n");
            return;
        }
        relative[i] = (int32_t)delta;
    }
    protect(stub, page_size, 5);
    for (unsigned i = first; i < 2; ++i) {
        const size_t length = i == 0 ? sizeof(expect0) : sizeof(expect1);
        image[at[i]] = 0xe9;
        memcpy(image + at[i] + 1, &relative[i], 4);
        memset(image + at[i] + 5, 0x90, length - 5);
    }
    printf("Async guard: ready (%u of 2 pool lookups%s%s)\n", 2 - first,
           first ? "; 0xc4cdc4 is the renderer guard's" : "", guard_mode == 2 ? ", TEST: skipping every record" : "");
}

/* #93: three more pool lookups, each copied into a stub as: the original load, test reg,reg,
 * jz skip, the rest of the displaced bytes, jmp back. The skip path lands where the game itself
 * skips the record (a stale or empty entry), so nothing is locked or half-done. Unlike the first
 * two sites, a register the game still needs can be live there (eax = loop count at 0xc4aa50),
 * so the skip path keeps every register: integer ones pushed, vector state via xsave, flags dead. */
static unsigned char *async_guard_emit(unsigned char *p, const void *bytes, size_t n) {
    memcpy(p, bytes, n);
    return p + n;
}
static unsigned char *async_guard_jmp_abs(unsigned char *p, uint64_t target) {   /* jmp [rip+0]; .quad */
    static const unsigned char op[] = {0xff, 0x25, 0, 0, 0, 0};
    p = async_guard_emit(p, op, sizeof(op));
    memcpy(p, &target, 8);
    return p + 8;
}
static void install_async_guard_more(Segment *segments, uint64_t count) {
    const char *mode = getenv("TLG_ASYNC_GUARD");
    const unsigned long guard_mode = mode ? strtoul(mode, NULL, 0) : 1;
    if (!guard_mode) return;
    unsigned regs[4];
    if (!__get_cpuid(1, &regs[0], &regs[1], &regs[2], &regs[3]) || !(regs[2] & (1u << 27))) {
        printf("Async guard: extra lookups unavailable (no OS xsave)\n");
        return;
    }
    __cpuid_count(0xd, 0, regs[0], regs[1], regs[2], regs[3]);
    if (regs[1] == 0 || regs[1] > 0xc00) {   /* ebx: xsave size for the enabled state */
        printf("Async guard: extra lookups unavailable (xsave area %u bytes)\n", regs[1]);
        return;
    }
    static const struct {
        uint64_t at, back, skip;
        unsigned char reg_test[3];   /* test reg,reg on the loaded register */
        unsigned char length;        /* displaced bytes: the load first (4 bytes), then the rest */
        unsigned char expect[11];
    } site[3] = {
        /* mov r13,[rdx+rax*8]; mov [rbp-0x500],rcx -> skip to 0xc4d9e5 (reload r13, next record) */
        {0xc4d8a9, 0xc4d8b4, 0xc4d9e5, {0x4d,0x85,0xed}, 11, {0x4c,0x8b,0x2c,0xc2, 0x48,0x89,0x8d,0x00,0xfb,0xff,0xff}},
        /* mov rcx,[rdx+rcx*8]; cmp dword [rcx+0x18],0 -> skip to 0xc4aa50 (the game's own skip) */
        {0xc4a3b5, 0xc4a3bd, 0xc4aa50, {0x48,0x85,0xc9}, 8, {0x48,0x8b,0x0c,0xca, 0x83,0x79,0x18,0x00}},
        /* mov r12,[rcx+rax*8]; lea r14,[r12+0x30] -> skip to 0xc4b0e0 (the game's own skip) */
        {0xc4afc5, 0xc4afce, 0xc4b0e0, {0x4d,0x85,0xe4}, 9, {0x4c,0x8b,0x24,0xc1, 0x4d,0x8d,0x74,0x24,0x30}},
    };
    for (unsigned i = 0; i < 3; ++i)
        if (!mapped(segments, count, site[i].at, site[i].length) ||
            memcmp(image + site[i].at, site[i].expect, site[i].length) ||
            !mapped(segments, count, site[i].skip, 1)) {
            printf("Async guard: extra lookups unavailable (code signature mismatch at 0x%" PRIx64 ")\n", site[i].at);
            return;
        }
    /* skip path: push rbp; mov rbp,rsp; push rax,rcx,rdx,rsi,rdi,r8-r11; and rsp,-64; sub rsp,0xc00;
     * zero the xsave header; eax=edx=-1; xsave64 [rsp]; rdi=site; rax=note; call rax; eax=edx=-1; xrstor64 [rsp];
     * lea rsp,[rbp-72]; pop r11-r8,rdi,rsi,rdx,rcx,rax; pop rbp; jmp skip */
    static const unsigned char save[] = {
        0x55, 0x48,0x89,0xe5, 0x50, 0x51, 0x52, 0x56, 0x57, 0x41,0x50, 0x41,0x51, 0x41,0x52, 0x41,0x53,
        0x48,0x83,0xe4,0xc0, 0x48,0x81,0xec,0x00,0x0c,0x00,0x00,
        /* xor eax,eax; mov [rsp+0x200+8k],rax (k 0..7): the xsave header must start zeroed */
        0x31,0xc0,
        0x48,0x89,0x84,0x24,0x00,0x02,0,0, 0x48,0x89,0x84,0x24,0x08,0x02,0,0,
        0x48,0x89,0x84,0x24,0x10,0x02,0,0, 0x48,0x89,0x84,0x24,0x18,0x02,0,0,
        0x48,0x89,0x84,0x24,0x20,0x02,0,0, 0x48,0x89,0x84,0x24,0x28,0x02,0,0,
        0x48,0x89,0x84,0x24,0x30,0x02,0,0, 0x48,0x89,0x84,0x24,0x38,0x02,0,0,
        0xb8,0xff,0xff,0xff,0xff, 0xba,0xff,0xff,0xff,0xff, 0x48,0x0f,0xae,0x24,0x24};
    static const unsigned char restore[] = {
        0xb8,0xff,0xff,0xff,0xff, 0xba,0xff,0xff,0xff,0xff, 0x48,0x0f,0xae,0x2c,0x24,
        0x48,0x8d,0x65,0xb8, 0x41,0x5b, 0x41,0x5a, 0x41,0x59, 0x41,0x58, 0x5f, 0x5e, 0x5a, 0x59, 0x58, 0x5d};
    unsigned char *stub = allocate(page_size), *p = stub, *entry[3];
    for (unsigned i = 0; i < 3; ++i) {
        entry[i] = p;
        p = async_guard_emit(p, site[i].expect, 4);                      /* the load */
        p = async_guard_emit(p, site[i].reg_test, 3);
        *p++ = guard_mode == 2 ? 0xeb : 0x74;                            /* jz skip (2: jmp, test only) */
        unsigned char *jz = p++;
        p = async_guard_emit(p, site[i].expect + 4, site[i].length - 4u);
        p = async_guard_jmp_abs(p, (uintptr_t)image + site[i].back);
        *jz = (unsigned char)(p - (jz + 1));
        p = async_guard_emit(p, save, sizeof(save));
        p = async_guard_abs(p, 0xbf, 2 + i, 0);                          /* rdi = site */
        p = async_guard_abs(p, 0xb8, (uintptr_t)async_guard_note, 0xd0);
        p = async_guard_emit(p, restore, sizeof(restore));
        p = async_guard_jmp_abs(p, (uintptr_t)image + site[i].skip);
    }
    if ((size_t)(p - stub) > page_size) fail("async guard: stub too large");
    int32_t relative[3];
    for (unsigned i = 0; i < 3; ++i) {
        const int64_t delta = (int64_t)(uintptr_t)entry[i] - (int64_t)(uintptr_t)(image + site[i].at + 5);
        if (delta < INT32_MIN || delta > INT32_MAX) {
            printf("Async guard: extra lookups unavailable (outside relative-jump range)\n");
            return;
        }
        relative[i] = (int32_t)delta;
    }
    protect(stub, page_size, 5);
    for (unsigned i = 0; i < 3; ++i) {
        image[site[i].at] = 0xe9;
        memcpy(image + site[i].at + 1, &relative[i], 4);
        memset(image + site[i].at + 5, 0x90, site[i].length - 5u);
    }
    printf("Async guard: ready (3 more pool lookups, #93%s)\n", guard_mode == 2 ? ", TEST: skipping every record" : "");
}

#ifdef _WIN32
/* Re-init lock (load crash #19, divide by zero at 0x149a1a0; TLG_REINIT_LOCK: 1 fix, the default;
 * 0 off). The main thread's job update re-inits a buffer wrapper (0xe44a80 from 0xe60c0f or
 * 0xe60dd2): its reset (0xe43620) drops the wrapper's node (+0x38) and clears its SRV/UAV bits
 * (+0x5c & 0x10) and extra bind flags (+0x60); the caller puts the flags back only after the
 * re-init returns (0xe60c1e, 0xe60de1). A render-thread consume (0xee5130) that refreshes the job
 * in that gap finds no node and builds one (0xc45170) from the half state: the buffer gets no
 * STRUCTURED flag while the view keeps the structured format 0, and the view create (0x14999e0)
 * divides by an element size of 0. Failing that view is no fix: the consume then stores the
 * missing node and reads it (0xee6f01). So both sides take one lock, as the game's own source would
 * have to: the job update from the re-init call until the flags are back, each of the consume's 8
 * node builds from the build until the node is stored (the call to 0xe44c50 right after). Re-inits
 * and node builds happen at loads, so the lock is almost never contended; a wait over 1 s goes on
 * without the lock and says so, so it can never hang the game. */
static uint32_t reinit_owner;   /* thread id holding the lock, 0 = free */
static unsigned reinit_depth;   /* nested takes by the owner */
static int64_t reinit_waits;

static ABI void reinit_lock(void) {
    const uint32_t self = (uint32_t)GetCurrentThreadId();
    if (__atomic_load_n(&reinit_owner, __ATOMIC_RELAXED) == self) {
        ++reinit_depth;
        return;
    }
    uint64_t start = 0;
    for (unsigned spin = 0;; ++spin) {
        uint32_t free_ = 0;
        if (__atomic_compare_exchange_n(&reinit_owner, &free_, self, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) break;
        if (spin < 100) {
            __builtin_ia32_pause();
            continue;
        }
        if (!start) start = GetTickCount64();
        const uint64_t waited = GetTickCount64() - start;
        if (waited > 1000) {
            printf("Re-init lock: thread %u gave up after %" PRIu64 " ms (held by thread %u), going on without it\n",
                   self, waited, __atomic_load_n(&reinit_owner, __ATOMIC_RELAXED));
            return;
        }
        Sleep(spin < 1000 ? 0 : 1);
    }
    if (!start) return;
    const int64_t n = __atomic_add_fetch(&reinit_waits, 1, __ATOMIC_RELAXED);
    if (n <= 20 || !(n % 100))
        printf("Re-init lock: thread %u waited %" PRIu64 " ms for a buffer re-init (%" PRId64 " so far)\n", self,
               GetTickCount64() - start, n);
}
static ABI void reinit_unlock(void) {
    if (__atomic_load_n(&reinit_owner, __ATOMIC_RELAXED) != (uint32_t)GetCurrentThreadId()) return;   /* gave up */
    if (reinit_depth) {
        --reinit_depth;
        return;
    }
    __atomic_store_n(&reinit_owner, 0, __ATOMIC_RELEASE);
}
/* push the 6 argument registers; sub rsp, 8; movabs rax, hook; call rax; add rsp, 8; pop them;
 * movabs rax, next; jmp rax (entered by the site's call, so next sees the site's arguments) */
static void reinit_stub(unsigned char *stub, uintptr_t hook, uintptr_t next) {
    static const unsigned char body[48] = {0x57, 0x56, 0x52, 0x51, 0x41,0x50, 0x41,0x51, 0x48,0x83,0xec,0x08,
        0x48,0xb8, 0,0,0,0,0,0,0,0, 0xff,0xd0, 0x48,0x83,0xc4,0x08, 0x41,0x59, 0x41,0x58, 0x59, 0x5a, 0x5e, 0x5f,
        0x48,0xb8, 0,0,0,0,0,0,0,0, 0xff,0xe0};
    memcpy(stub, body, sizeof(body));
    memcpy(stub + 14, &hook, 8);
    memcpy(stub + 38, &next, 8);
}
static void install_reinit_lock(Segment *segments, uint64_t count) {
    const char *mode = getenv("TLG_REINIT_LOCK");
    if (mode && !strtoul(mode, NULL, 0)) return;
    /* each site is a call: stubs 0 and 1 take the lock and go on to the call's target, stub 2
     * releases it first */
    static const struct { uint64_t site, target; unsigned stub; } calls[] = {
        {0xe60c0f, 0xe44a80, 0}, {0xe60dd2, 0xe44a80, 0},   /* job update: the re-init */
        {0xee5240, 0xc45170, 1}, {0xee64d0, 0xc45170, 1}, {0xee6660, 0xc45170, 1}, {0xee67f0, 0xc45170, 1},
        {0xee6975, 0xc45170, 1}, {0xee6af5, 0xc45170, 1}, {0xee6c75, 0xc45170, 1}, {0xee6df3, 0xc45170, 1},
        {0xee525c, 0xe44c50, 2}, {0xee64ee, 0xe44c50, 2}, {0xee667e, 0xe44c50, 2}, {0xee680e, 0xe44c50, 2},
        {0xee6993, 0xe44c50, 2}, {0xee6b13, 0xe44c50, 2}, {0xee6c93, 0xe44c50, 2}, {0xee6e11, 0xe44c50, 2}};
    /* job update: or [r12+0x5c], ebx (the flags back), made a call to stub 3 */
    static const unsigned char flags_back[5] = {0x41,0x09,0x5c,0x24,0x5c};
    static const uint64_t restores[2] = {0xe60c1e, 0xe60de1};
    const unsigned ncalls = sizeof(calls) / sizeof(calls[0]);
    for (unsigned i = 0; i < ncalls; ++i) {
        int32_t relative;
        if (!mapped(segments, count, calls[i].site, 5) || image[calls[i].site] != 0xe8) goto mismatch;
        memcpy(&relative, image + calls[i].site + 1, 4);
        if (calls[i].site + 5 + (int64_t)relative != calls[i].target) goto mismatch;
    }
    for (unsigned i = 0; i < 2; ++i)
        if (!mapped(segments, count, restores[i], 5) || memcmp(image + restores[i], flags_back, 5)) goto mismatch;
    unsigned char *stub = allocate(page_size);
    reinit_stub(stub, (uintptr_t)reinit_lock, (uintptr_t)image + 0xe44a80);
    reinit_stub(stub + 64, (uintptr_t)reinit_lock, (uintptr_t)image + 0xc45170);
    reinit_stub(stub + 128, (uintptr_t)reinit_unlock, (uintptr_t)image + 0xe44c50);
    /* or [r12+0x5c], ebx; push rax, rcx, rdx, rsi, rdi, r8-r11; movabs rax, unlock; call rax; pop them;
     * ret (the code after only overwrites the flags) */
    static const unsigned char back[44] = {0x41,0x09,0x5c,0x24,0x5c, 0x50, 0x51, 0x52, 0x56, 0x57, 0x41,0x50,
        0x41,0x51, 0x41,0x52, 0x41,0x53, 0x48,0xb8, 0,0,0,0,0,0,0,0, 0xff,0xd0, 0x41,0x5b, 0x41,0x5a, 0x41,0x59,
        0x41,0x58, 0x5f, 0x5e, 0x5a, 0x59, 0x58, 0xc3};
    const uintptr_t unlock = (uintptr_t)reinit_unlock;
    memcpy(stub + 192, back, sizeof(back));
    memcpy(stub + 212, &unlock, 8);
    for (unsigned i = 0; i < ncalls + 2; ++i) {
        const uint64_t site = i < ncalls ? calls[i].site : restores[i - ncalls];
        const int64_t delta = (int64_t)(uintptr_t)(stub + 64 * (i < ncalls ? calls[i].stub : 3)) -
                              (int64_t)(uintptr_t)(image + site + 5);
        if (delta < INT32_MIN || delta > INT32_MAX) {
            printf("Re-init lock: unavailable (outside relative-call range)\n");
            return;
        }
    }
    protect(stub, page_size, 5);
    for (unsigned i = 0; i < ncalls + 2; ++i) {
        const uint64_t site = i < ncalls ? calls[i].site : restores[i - ncalls];
        const int32_t relative = (int32_t)((int64_t)(uintptr_t)(stub + 64 * (i < ncalls ? calls[i].stub : 3)) -
                                           (int64_t)(uintptr_t)(image + site + 5));
        image[site] = 0xe8;
        memcpy(image + site + 1, &relative, 4);
    }
    printf("Re-init lock: ready\n");
    return;
mismatch:
    printf("Re-init lock: unavailable (code signature mismatch)\n");
}
#endif

/* Trico copy guard (boot crash: read of 0x478 at 0xe19214, issue #37; TLG_TRICO_GUARD: 1 fix, the
 * default; 0 off). The per-frame copy of scene data (0xe15db0, run as a job by the flip task) finds
 * the object named "Condor" by name and asks it for its model part (0xd73040), with no check for
 * "none". A Lua Clone (0xd8a050) running as another job adds Trico's parts while that copy runs:
 * crashes found Trico with 4 of its 20 parts (all 20 100 ms later), already marked ready
 * (+0x16 & 2), so the ready bit does not tell. Every later read in the copy is checked by the game
 * (bone count, bone lookup, missing bone); the model part is the one that is not. The call to
 * 0xd73040 now goes through a stub: a part, the copy goes on; none, it leaves for the copy's own
 * "no Trico" path (0xe19320, the code a missing Trico takes; it only uses r12, r15 and rax), so
 * that frame has no Trico bones and the next frame has them. */
static int64_t trico_guard_skips;

static ABI void trico_guard_skip(void) {
    const int64_t n = __atomic_add_fetch(&trico_guard_skips, 1, __ATOMIC_RELAXED);
    if (n <= 10 || !(n % 1000))
        printf("Trico guard: skipped a Trico without its model part yet (%" PRId64 " so far)\n", n);
}
static void install_trico_guard(Segment *segments, uint64_t count) {
    const char *mode = getenv("TLG_TRICO_GUARD");
    if (mode && !strtoul(mode, NULL, 0)) return;
    static const uint64_t site = 0xe1920f, target = 0xd73040, no_trico = 0xe19320;
    /* mov rdi, rbx; call 0xd73040; cmp dword [rax+0x478], 0 */
    static const unsigned char before[3] = {0x48,0x89,0xdf}, after[7] = {0x83,0xb8,0x78,0x04,0x00,0x00,0x00};
    int32_t relative;
    if (!mapped(segments, count, site - 3, 15) || memcmp(image + site - 3, before, 3) || image[site] != 0xe8 ||
        memcmp(image + site + 5, after, 7))
        goto mismatch;
    memcpy(&relative, image + site + 1, 4);
    if (site + 5 + (int64_t)relative != target) goto mismatch;
    /* sub rsp, 8; movabs rax, target; call rax; add rsp, 8; test rax, rax; jz skip; ret;
     * skip: add rsp, 8 (the site's return); movabs rax, trico_guard_skip; call rax; movabs rax, no_trico; jmp rax */
    static const unsigned char body[54] = {0x48,0x83,0xec,0x08, 0x48,0xb8, 0,0,0,0,0,0,0,0, 0xff,0xd0,
        0x48,0x83,0xc4,0x08, 0x48,0x85,0xc0, 0x74,0x01, 0xc3,
        0x48,0x83,0xc4,0x08, 0x48,0xb8, 0,0,0,0,0,0,0,0, 0xff,0xd0, 0x48,0xb8, 0,0,0,0,0,0,0,0, 0xff,0xe0};
    unsigned char *stub = allocate(page_size);
    const uintptr_t to_target = (uintptr_t)image + target, to_skip = (uintptr_t)trico_guard_skip,
                    to_no_trico = (uintptr_t)image + no_trico;
    memcpy(stub, body, sizeof(body));
    memcpy(stub + 6, &to_target, 8);
    memcpy(stub + 32, &to_skip, 8);
    memcpy(stub + 44, &to_no_trico, 8);
    const int64_t delta = (int64_t)(uintptr_t)stub - (int64_t)(uintptr_t)(image + site + 5);
    if (delta < INT32_MIN || delta > INT32_MAX) {
        printf("Trico guard: unavailable (outside relative-call range)\n");
        return;
    }
    protect(stub, page_size, 5);
    relative = (int32_t)delta;
    memcpy(image + site + 1, &relative, 4);
    printf("Trico guard: ready\n");
    return;
mismatch:
    printf("Trico guard: unavailable (code signature mismatch)\n");
}

/* G3PATCH2 (patches.py): the patches' image base, then byte writes at image offsets, applied
 * after relocation. A write may replace a whole base-relative pointer slot (60/90 FPS++ swap
 * function pointers): the patch holds the address at the patches' base, rebased here. */
static void apply_patches(const char *path, Segment *segments, uint64_t ns, const Reloc *relocs, uint64_t nr) {
    FILE *f=fopen(path,"rb");
    char magic[8];
    if (!f || fread(magic,1,8,f)!=8 || memcmp(magic,"G3PATCH2",8)) fail("invalid patch file");
    uint64_t base=read64(f), count=read64(f), bytes=0, rebased=0;
    unsigned char data[4096];
    for (uint64_t i=0;i<count;++i) {
        uint64_t offset=read64(f), length=read64(f);
        if (!length || length>sizeof(data) || !mapped(segments,ns,offset,length) || fread(data,1,length,f)!=length)
            fail("bad patch entry");
        uint64_t slots[sizeof(data)/8]; size_t nslots=0;
        for (uint64_t r=0;r<nr;++r) {
            if (!(relocs[r].target<offset+length && offset<relocs[r].target+8)) continue;
            uint64_t target=relocs[r].target, value;
            if (relocs[r].kind || target<offset || target+8>offset+length) fail("patch overlaps a relocation");
            memcpy(&value,data+(target-offset),8);
            if (value<base || !mapped(segments,ns,value-base,1)) fail("patch writes a pointer outside the image");
            slots[nslots++]=target;
        }
        memcpy(image+offset,data,length);
        for (size_t s=0;s<nslots;++s) {
            uint64_t value;
            memcpy(&value,image+slots[s],8);
            value=(uint64_t)(uintptr_t)image+(value-base);
            memcpy(image+slots[s],&value,8);
        }
        rebased+=nslots;
        bytes+=length;
    }
    if (fgetc(f)!=EOF) fail("trailing data in patch file");
    fclose(f);
    printf("Patches: %" PRIu64 " writes, %" PRIu64 " bytes applied, %" PRIu64 " pointers rebased\n",count,bytes,rebased);
}
/* Restarts the game through run.sh (the settings menu: a new render resolution is a patch
 * applied at start). Descriptors are closed first so the old GPU device and its memory are
 * released before the new process opens its own. */
void runtime_restart(void) {
    tlggpu_flush_cache();
    fflush(NULL);
#ifdef _WIN32
    /* run.py sets TLG_RESTART_COMMAND: the launch command line, started again (new patches). */
    const char *command=getenv("TLG_RESTART_COMMAND");
    puts("Runtime: restarting through run.py");
    if (!command || !*command) { fputs("runtime_restart: TLG_RESTART_COMMAND is not set\n",stderr); _exit(1); }
    char *line=_strdup(command);
    /* Same output handles: a launcher reading the game's log keeps reading the new launch. */
    STARTUPINFOA startup={.cb=sizeof(startup),.dwFlags=STARTF_USESTDHANDLES,
                          .hStdInput=GetStdHandle(STD_INPUT_HANDLE),.hStdOutput=GetStdHandle(STD_OUTPUT_HANDLE),
                          .hStdError=GetStdHandle(STD_ERROR_HANDLE)};
    PROCESS_INFORMATION process;
    if (!line || !CreateProcessA(NULL,line,NULL,NULL,TRUE,0,NULL,NULL,&startup,&process)) {
        fprintf(stderr,"runtime_restart: CreateProcess failed (%lu)\n",GetLastError()); _exit(1);
    }
    CloseHandle(process.hThread); CloseHandle(process.hProcess);
    /* The new launch waits for this process's GPU device to go away (run.py --after). */
    TerminateProcess(GetCurrentProcess(),0);
#else
    /* Packaged builds have no run.sh: run.py/tlg_run.py sets TLG_RESTART_COMMAND to the launch
     * command line (the same as Windows). Fall back to run.sh for a source checkout. */
    const char *command=getenv("TLG_RESTART_COMMAND");
    if (command && *command) {
        puts("Runtime: restarting through TLG_RESTART_COMMAND");
        syscall(SYS_close_range, 3u, ~0u, 0u);
        execl("/bin/sh", "sh", "-c", command, (char *)NULL);
        perror("runtime_restart: exec");
        _exit(1);
    }
    puts("Runtime: restarting through run.sh");
    syscall(SYS_close_range, 3u, ~0u, 0u);
    execlp("bash", "bash", "run.sh", (char *)NULL);
    perror("runtime_restart: exec");
    _exit(1);
#endif
}

/* The guest code needs the PS4's instruction sets (#33, #66); TLG_CPU_CHECK=0 skips this. A
 * missing fatal set prints STOP and returns 0; the rewritable ones go to cpu_missing_sets, named
 * in missing. */
static int cpu_supported(char *missing, size_t size) {
    missing[0] = 0;
    const char *check = getenv("TLG_CPU_CHECK");
    if (check && !strcmp(check, "0")) return 1;
    const CpuFeatureWords words = cpu_feature_words();
    if (cpu_missing_fatal(words, missing, size)) {
        printf("STOP: this CPU lacks instruction sets the game's code uses: %s "
               "(Intel Sandy Bridge 2011 or newer, or AMD FX or newer, is needed)\n", missing);
        return 0;
    }
    cpu_missing_sets = cpu_missing_rewritable(words, missing, size);
    return 1;
}

/* tlg: system specs at the top of every log, Advanced logging or not (#79): CPU model and
 * threads, RAM, OS. The GPU, VRAM and driver line comes from the Vulkan instance. */
static void log_system_specs(void) {
    char brand[49] = {0};
    unsigned regs[4];
    if (__get_cpuid(0x80000000, &regs[0], &regs[1], &regs[2], &regs[3]) && regs[0] >= 0x80000004) {
        for (unsigned leaf = 0; leaf < 3; ++leaf) {
            __get_cpuid(0x80000002 + leaf, &regs[0], &regs[1], &regs[2], &regs[3]);
            memcpy(brand + leaf * 16, regs, 16);
        }
    }
    const char *cpu = brand;
    while (*cpu == ' ') ++cpu;
    for (size_t n = strlen(brand); n && brand[n - 1] == ' '; --n) brand[n - 1] = 0;
    unsigned long long ram_mib = 0, ram_free_mib = 0;
    unsigned threads = 0;
    char os[96] = "unknown";
#ifdef _WIN32
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    threads = si.dwNumberOfProcessors;
    MEMORYSTATUSEX ms = {.dwLength = sizeof ms};
    if (GlobalMemoryStatusEx(&ms)) {
        ram_mib = ms.ullTotalPhys >> 20;
        ram_free_mib = ms.ullAvailPhys >> 20;
    }
    /* GetVersionEx lies past Windows 8 without a manifest; RtlGetVersion does not. */
    typedef LONG(WINAPI * RtlGetVersionFn)(OSVERSIONINFOW *);
    RtlGetVersionFn rtl_get_version =
        (RtlGetVersionFn)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "RtlGetVersion");
    OSVERSIONINFOW ver = {.dwOSVersionInfoSize = sizeof ver};
    if (rtl_get_version && rtl_get_version(&ver) == 0) {
        snprintf(os, sizeof os, "Windows %lu.%lu build %lu", ver.dwMajorVersion, ver.dwMinorVersion,
                 ver.dwBuildNumber);
    }
#else
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    threads = n > 0 ? (unsigned)n : 0;
    long pages = sysconf(_SC_PHYS_PAGES), avail = sysconf(_SC_AVPHYS_PAGES), page = sysconf(_SC_PAGESIZE);
    if (pages > 0 && page > 0) ram_mib = ((unsigned long long)pages * page) >> 20;
    if (avail > 0 && page > 0) ram_free_mib = ((unsigned long long)avail * page) >> 20;
    FILE *f = fopen("/etc/os-release", "r");
    if (f) {
        char line[160];
        while (fgets(line, sizeof line, f)) {
            if (!strncmp(line, "PRETTY_NAME=", 12)) {
                char *v = line + 12;
                if (*v == '"') ++v;
                v[strcspn(v, "\"\n")] = 0;
                snprintf(os, sizeof os, "%.95s", v); /* os[96]: gcc -Werror=format-truncation */
                break;
            }
        }
        fclose(f);
    }
#endif
    printf("System: CPU %s, %u threads; RAM %llu MiB (%llu MiB free); OS %s\n",
           *cpu ? cpu : "unknown", threads, ram_mib, ram_free_mib, os);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
#ifndef _WIN32
    /* Keep host heap objects handed to the guest (thread handles, TLS) in the
       non-PIE brk heap, i.e. below 1 TiB: the guest packs pointers into 40 bits. */
    mallopt(M_ARENA_MAX,1);
    mallopt(M_MMAP_THRESHOLD,32*1024*1024);
#endif
    if (argc == 2 && !strcmp(argv[1], "--vulkan-only")) return vulkan_smoke();
    char missing[128];
    if (argc == 2 && !strcmp(argv[1], "--cpu-features")) {
        if (!cpu_supported(missing, sizeof missing)) return 20;
        if (cpu_missing_sets) printf("CPU: missing %s\n", missing);
        else puts("CPU: complete");
        return 0;
    }
#ifdef _WIN32
    /* The PS4 user range must stay free of host allocations (GPU driver, heaps), and the guest
     * TCB needs one of the 64 TEB TLS slots before DLLs (Vulkan drivers) take them. */
    runtime_memory_reserve();
    runtime_thread_tcb_offset();
#endif
    int cpu_only = 0, strict_imports = 0, check_imports = 0;
    unsigned timeout_seconds = 10;
    const char *content_profile=NULL, *app0=NULL, *user_dir=NULL, *patch_file=NULL, *isa_file=NULL;
    for (int i = 2; i < argc; ++i) {
        if (!strcmp(argv[i], "--cpu-only")) cpu_only = 1;
        else if (!strcmp(argv[i], "--strict-imports")) strict_imports = 1;
        else if (!strcmp(argv[i], "--check-imports")) check_imports = 1;
        else if (!strcmp(argv[i], "--content-profile") && i+1<argc) content_profile=argv[++i];
        else if (!strcmp(argv[i], "--app0") && i+1<argc) app0=argv[++i];
        else if (!strcmp(argv[i], "--user") && i+1<argc) user_dir=argv[++i];
        else if (!strcmp(argv[i], "--patches") && i+1<argc) patch_file=argv[++i];
        else if (!strcmp(argv[i], "--isa-rewrite") && i+1<argc) isa_file=argv[++i];
        else if (!strcmp(argv[i], "--timeout") && i+1<argc) timeout_seconds=(unsigned)strtoul(argv[++i],NULL,10);
        else { fprintf(stderr, "Unknown option: %s\n", argv[i]); return 1; }
    }
    if (argc < 2) {
        fprintf(stderr, "Usage: %s boot.bin [--cpu-only] [--strict-imports] [--check-imports] [--content-profile file] [--app0 dir] [--user dir] [--patches file] [--isa-rewrite file] [--timeout seconds] | --vulkan-only | --cpu-features\n", argv[0]);
        return 1;
    }
    log_system_specs();
    if (!cpu_supported(missing, sizeof missing)) return 20;
    if (cpu_missing_sets) printf("CPU: missing %s\n", missing);
    /* TLG_ISA_REWRITE=0 never rewrites, =1 rewrites every emulated site (MOVBE,
     * BMI1, LZCNT, SSE4A: a test on a complete CPU; F16C left out, its sites are never emulated), a
     * list such as "sse4a" or "movbe,bmi1" rewrites those sets; by default the sets the CPU lacks. */
    const char *policy = getenv("TLG_ISA_REWRITE");
    int policy_valid;
    const unsigned isa_forced = cpu_sets_named(policy, &policy_valid);
    if (!policy_valid) printf("ISA: TLG_ISA_REWRITE=%s ignored (use 0, 1 or a list of movbe, bmi1, lzcnt, sse4a)\n", policy);
    const int forced = isa_forced != 0;
    unsigned isa_sets = forced ? isa_forced | cpu_missing_sets : policy && !strcmp(policy, "0") ? 0 : cpu_missing_sets;
    if (cpu_missing_sets && !isa_sets) {
        printf("STOP: this CPU lacks %s and the rewrite is disabled (TLG_ISA_REWRITE=0)\n", missing);
        return 20;
    }
    if (cpu_missing_sets && !isa_file) {
        printf("STOP: this CPU lacks %s and no rewrite table matches the image\n", missing);
        return 20;
    }
    /* Red-zone protection (scripts/red_zone.py, the table's G3RZONE1 section): guest code keeps data
     * below rsp (SysV red zone) and Windows' exception dispatch overwrites it on every fault (#29,
     * #41). On by default on Windows; TLG_RED_ZONE_REWRITE=1 forces it (Linux tests, with
     * TLG_CLOBBER_RED_ZONE), =0 turns it off. */
    const char *red_zone_policy = getenv("TLG_RED_ZONE_REWRITE");
#ifdef _WIN32
    int red_zone_on = !(red_zone_policy && !strcmp(red_zone_policy, "0"));
#else
    int red_zone_on = red_zone_policy && !strcmp(red_zone_policy, "1");
#endif
    if (content_profile) {
        FILE *profile=fopen(content_profile,"rb");
        unsigned char data[28];
        if (!profile) fail("cannot open content profile");
        if (fread(data,1,sizeof(data),profile)!=sizeof(data) || fgetc(profile)!=EOF || memcmp(data,"G3CONT01",8)) fail("invalid content profile");
        fclose(profile);
        uint32_t values[5];
        for (unsigned i=0;i<5;++i) {
            unsigned char *p=data+8+i*4;
            values[i]=(uint32_t)p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;
        }
        runtime_content_configure(values);
    }
    if (app0) {
        runtime_file_configure(app0, user_dir ? user_dir : "user");
        char sfo[4096], id[16]="";
        snprintf(sfo,sizeof(sfo),"%s/sce_sys/param.sfo",app0);
        if (sfo_value(sfo,"INSTALL_DIR_SAVEDATA",id,sizeof(id),NULL) || sfo_value(sfo,"TITLE_ID",id,sizeof(id),NULL))
            runtime_savedata_configure(id);
    }
    tlggpu_register_kernel();
#ifdef _WIN32
    SYSTEM_INFO system_info; GetSystemInfo(&system_info); page_size = system_info.dwPageSize;
    const char *site_diag=getenv("TLG_READBACK_REUSE_DIAG");
    fault_site_diag=site_diag && site_diag[0]=='1' && site_diag[1]=='\0';
    AddVectoredExceptionHandler(1, vectored_fault);
    SetUnhandledExceptionFilter(unhandled_fault);
    signal(SIGABRT, fatal_abort);
    if (getenv("TLG_STRICT_HANDLES")) {
        PROCESS_MITIGATION_STRICT_HANDLE_CHECK_POLICY strict={0};
        strict.RaiseExceptionOnInvalidHandleReference=1;
        strict.HandleExceptionsPermanentlyEnabled=1;
        if (!SetProcessMitigationPolicy(ProcessStrictHandleCheckPolicy,&strict,sizeof(strict)))
            fprintf(stderr,"TLG_STRICT_HANDLES: policy not set (%lu)\n",GetLastError());
    }
    (void)timeout_seconds; /* no watchdog on Windows */
#else
    page_size = (size_t)sysconf(_SC_PAGESIZE);
    {
        const char *clobber = getenv("TLG_CLOBBER_RED_ZONE");
        long bytes = clobber ? strtol(clobber, NULL, 0) : 0;
        clobber_red_zone = bytes == 1 ? 128 : bytes > 0 && bytes <= 65536 ? (unsigned)bytes : 0;
        if (clobber_red_zone) {
            printf("Test: fault handler zeroes %u bytes below the guest rsp (TLG_CLOBBER_RED_ZONE)\n", clobber_red_zone);
            runtime_set_thread_start_hook(clobber_thread_init);
        }
    }
    struct sigaction sa = {0}; sa.sa_sigaction = fault; sa.sa_flags = SA_SIGINFO | (clobber_red_zone > 128 ? SA_ONSTACK : 0);
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL); sigaction(SIGILL, &sa, NULL); sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGTRAP, &sa, NULL); /* int3 ISA sites */
    /* A guest divide by zero (SIGFPE, the signal behind the load crash of issue #19) and an abort()
     * from the host runtime (SIGABRT, where an uncaught C++ exception or a failed assert ends up)
     * used to kill the process with the default action: no report, and the buffered log lost. Both
     * end in the report below now, so a crash always leaves a fault line to read. */
    sigaction(SIGFPE, &sa, NULL); sigaction(SIGABRT, &sa, NULL);
    Dl_info self_info;
    if (dladdr((void *)main,&self_info)) exe_base=(uintptr_t)self_info.dli_fbase;
    struct sigaction dump = {0}; dump.sa_sigaction = thread_dump; dump.sa_flags = SA_SIGINFO|SA_RESTART;
    sigemptyset(&dump.sa_mask); sigaction(SIGUSR2, &dump, NULL);
    struct sigaction request = {0}; request.sa_sigaction = dump_request; request.sa_flags = SA_SIGINFO|SA_RESTART;
    sigemptyset(&request.sa_mask); sigaction(SIGUSR1, &request, NULL);
    struct sigaction alarm_action = {0}; alarm_action.sa_sigaction = watchdog; alarm_action.sa_flags = SA_SIGINFO;
    sigemptyset(&alarm_action.sa_mask); sigaction(SIGALRM, &alarm_action, NULL);
    alarm(timeout_seconds); /* 0 disables the watchdog */
#endif
    FILE *f = fopen(argv[1], "rb");
    if (!f) fail("cannot open boot file; run prepare.py first");
    char magic[8];
    if (fread(magic, 1, 8, f) != 8 || (memcmp(magic, "G3PROBE1", 8) && memcmp(magic, "G3PROBE2", 8) && memcmp(magic,"G3PROBE3",8) && memcmp(magic,"G3PROBE4",8) && memcmp(magic,"G3PROBE5",8))) fail("bad boot file signature");
    uint64_t size = read64(f), entry = read64(f), ns = read64(f), nr = read64(f);
    import_count = read64(f);
    uint64_t capabilities = memcmp(magic, "G3PROBE1", 8) ? read64(f) : 0;
    if (capabilities & ~UINT64_C(1)) fail("unknown runtime capabilities");
    runtime_start(strict_imports ? 0 : capabilities);
    if (!size || size > 512*1024*1024 || entry >= size || !ns || ns > 64 || nr > 1000000 || import_count > 100000)
        fail("boot file limits exceeded");
    int multi=!memcmp(magic,"G3PROBE5",8);
    int linked=!memcmp(magic,"G3PROBE3",8) || !memcmp(magic,"G3PROBE4",8) || multi;
    int native_libc=linked && !strict_imports && (capabilities&1);
    uint64_t main_tls[4]={0};
    uint64_t nb=0,procparam=0;
    uint64_t *bindings=calloc(import_count ? import_count : 1,sizeof(*bindings));
    uint64_t *binding_kinds=calloc(import_count ? import_count : 1,sizeof(*binding_kinds));
    if (!bindings || !binding_kinds) fail("allocation failed");
    if (multi) {
        /* G3PROBE5: procparam, eboot TLS, module table, bindings (link_modules.py). */
        procparam=read64(f);
        for (int i=0;i<4;++i) main_tls[i]=read64(f);
        module_count=read64(f);
        if (!module_count || module_count>sizeof(modules)/sizeof(*modules)) fail("invalid module count");
        for (uint64_t m=0;m<module_count;++m) {
            LinkedModule *x=&modules[m];
            x->base=read64(f); x->size=read64(f); x->init=read64(f); x->tls_address=read64(f);
            x->tls_memsz=read64(f); x->tls_filesz=read64(f); x->tls_module=read64(f);
        }
        nb=read64(f);
    } else if (linked) {
        LinkedModule *x=&modules[0];
        module_count=1;
        x->base=read64(f); x->size=read64(f); x->init=read64(f);
        x->tls_address=read64(f); x->tls_memsz=read64(f); x->tls_filesz=read64(f); x->tls_module=2; nb=read64(f);
        procparam=read64(f);
        if (!memcmp(magic,"G3PROBE4",8)) for (int i=0;i<4;++i) main_tls[i]=read64(f);
    }
    if (linked) {
        if (main_tls[1]>main_tls[2] || main_tls[2]>1024*1024 || main_tls[0]>size ||
            main_tls[1]>size-main_tls[0] || (main_tls[3] & (main_tls[3]-1)) || main_tls[3]>4096)
            fail("invalid eboot TLS metadata");
        for (uint64_t m=0;m<module_count;++m) {
            LinkedModule *x=&modules[m];
            if (x->base>=size || !x->size || x->size>size-x->base || x->init<x->base || x->init-x->base>=x->size ||
                (x->tls_module && (x->tls_address>=size || x->tls_memsz>size-x->tls_address || x->tls_memsz>1024*1024 ||
                                   x->tls_filesz>x->tls_memsz || x->tls_module<2 || x->tls_module>7)))
                fail("invalid linked module metadata");
        }
        if (nb>import_count) fail("invalid binding count");
        for (uint64_t i=0;i<nb;++i) {
            uint64_t index=read64(f),address=read64(f),kind=read64(f);
            int inside=0;
            for (uint64_t m=0;m<module_count;++m)
                if (address>=modules[m].base && address-modules[m].base<modules[m].size) inside=1;
            if (index>=import_count || !inside || (kind!=1 && kind!=2) || bindings[index]) fail("invalid native binding");
            bindings[index]=address; binding_kinds[index]=kind;
        }
    }
    Segment *segments = calloc(ns, sizeof(*segments));
    Reloc *relocs = calloc(nr ? nr : 1, sizeof(*relocs));
    names = calloc(import_count ? import_count : 1, sizeof(*names));
    if (!segments || !relocs || !names) fail("allocation failed");
    for (uint64_t i = 0; i < ns; ++i) {
        segments[i].address = read64(f);
        segments[i].size = read64(f);
        segments[i].flags = read64(f);
        if (segments[i].address > size || segments[i].size > size - segments[i].address ||
            segments[i].address % page_size || segments[i].flags > 7) fail("bad segment");
    }
    if (fread(names, 128, import_count, f) != import_count) fail("truncated import names");
    for (uint64_t i = 0; i < import_count; ++i)
        if (!memchr(names[i], 0, 128)) fail("unterminated import name");
    for (uint64_t i = 0; i < nr; ++i) {
        relocs[i].target = read64(f);
        relocs[i].kind = read64(f);
        relocs[i].value = read64(f);
        relocs[i].addend = read64(f);
        if (!mapped(segments, ns, relocs[i].target, 8) || relocs[i].kind > 2 ||
            (relocs[i].kind && relocs[i].value >= import_count) ||
            (relocs[i].kind != 2 && relocs[i].addend) || relocs[i].addend >= page_size) fail("bad relocation");
    }
    for (uint64_t m=0;m<module_count;++m)
        if (!mapped(segments,ns,modules[m].init,1) || (modules[m].tls_module && !mapped(segments,ns,modules[m].tls_address,modules[m].tls_memsz)))
            fail("unmapped module metadata");
    if (module_count && !mapped(segments,ns,procparam,64)) fail("unmapped procparam");
    for (uint64_t i=0;i<import_count;++i) {
        if (!bindings[i]) continue;
        if (!mapped(segments,ns,bindings[i],1)) fail("unmapped native export");
        if (binding_kinds[i]==1) {
            int executable=0;
            for (uint64_t s=0;s<ns;++s)
                if ((segments[s].flags&1) && bindings[i]>=segments[s].address &&
                    bindings[i]-segments[s].address<segments[s].size) executable=1;
            if (!executable) fail("native function is not executable");
        }
    }
    isa_table = (isa_sets || red_zone_on) && isa_file ? isa_table_load(isa_file) : NULL;
    if (!isa_table && cpu_missing_sets) { printf("STOP: this CPU lacks %s and no rewrite table matches the image\n", missing); return 20; }
    /* The stubs follow the image in the same low mapping (rel32 jmps reach them): the emulation
     * stubs, then the red-zone stub code at the offset scripts/red_zone.py encoded it for. */
    size_t stub_area = isa_table ? round_page(isa_stub_area_size(isa_table)) : 0;
    size_t red_zone_area = 0;
    if (red_zone_on) {
        if (!isa_table || !isa_table->rz) printf("Red zone: protection unavailable (no red-zone section in the rewrite table)\n");
        else if (isa_table->rz_code_offset != round_page(size) + stub_area) printf("Red zone: protection unavailable (stub offset does not match this page size)\n");
        else red_zone_area = round_page(isa_red_zone_code_size(isa_table));
        if (!red_zone_area) red_zone_on = 0;
    }
    /* Guard the TLG AsyncMap result consumer before it dereferences the table entry.
     * The exact 1.03 code signature is checked below; set TLG_RENDERER_GUARD=0 to opt out. */
    const char *guard_env = getenv("TLG_RENDERER_GUARD");
    const int guard_requested = !guard_env || !strcmp(guard_env,"1");
    size_t guard_area = guard_requested ? 2 * page_size : 0;
    image = allocate(round_page(size) + stub_area + red_zone_area + guard_area);
    unsigned char *stubs = image + round_page(size);
#ifndef _WIN32
    guest_code_end = (uintptr_t)image + round_page(size) + stub_area + red_zone_area + guard_area;
#endif
    if (fread(image, 1, size, f) != size || fgetc(f) != EOF) fail("incorrect memory image size");
    fclose(f);
    if (isa_table && isa_table_matches(isa_table, image, size)) {
        if (cpu_missing_sets) {
            printf("STOP: this CPU lacks %s and no rewrite table matches the image\n", missing);
            return 20;
        }
        printf("Red zone: protection unavailable (the rewrite table is for another image)\n");
        isa_table = NULL;
        red_zone_on = 0;
    }
    if (!cpu_only) {
        char title[128]="God of War III", serial[16]="UNKNOWN", sfo[4096];
        uint32_t attributes=0;
        snprintf(sfo,sizeof(sfo),"%s/sce_sys/param.sfo",app0 ? app0 : ".");
        sfo_value(sfo,"TITLE",title,sizeof(title),NULL);
        sfo_value(sfo,"TITLE_ID",serial,sizeof(serial),NULL);
        sfo_value(sfo,"ATTRIBUTE",NULL,0,&attributes);
        uint64_t sdk=0;
        if (procparam) memcpy(&sdk,image+procparam+16,8); /* procparam: size, magic, count, sdk_version */
        TlgGpuConfig gpu={title,serial,user_dir ? user_dir : "user",(uint32_t)sdk,attributes,1920,1080};
        gpu_enabled=1; /* page tracking starts while the rasterizer registers guest memory */
        if (tlggpu_init(&gpu)) fail("GPU initialization failed");
        printf("GPU: window and Vulkan presenter ready; SDK 0x%08x, %u HLE symbols\n",(unsigned)sdk,tlggpu_symbol_count());
    }
    unsigned char *traps = allocate(round_page((import_count + 1) * 32));
    unsigned char *data_traps = allocate((import_count + 1) * page_size);
    protect(data_traps, (import_count + 1) * page_size, 0);
    for (uint64_t i = 0; i < import_count; ++i) {
        unsigned char *t = traps + i * 32;
        /* SysV: mov edi, index; movabs rax, handler; jmp rax. No fake return values. */
        uint32_t index = (uint32_t)i;
        uintptr_t handler = (uintptr_t)unresolved;
        t[0] = 0x48; t[1] = 0x89; t[2] = 0xfe; /* mov rsi,rdi: preserve arg0 */
        t[3] = 0xbf; memcpy(t + 4, &index, 4);
        t[8] = 0x48; t[9] = 0xb8; memcpy(t + 10, &handler, 8);
        t[18] = 0xff; t[19] = 0xe0;
    }
    const char *import_trace = getenv("TLG_IMPORT_TRACE");
    if (import_trace && *import_trace) {
        trace_limit = atoi(import_trace) > 0 ? (uint32_t)atoi(import_trace) : 50;
        trace_stubs = allocate(round_page((import_count + 1) * TRACE_STUB_SIZE));
        trace_made = calloc(import_count + 1, sizeof(*trace_made));
        trace_counts = calloc(import_count + 1, sizeof(*trace_counts));
        if (!trace_made || !trace_counts) fail("allocation failed");
    }
    for (uint64_t i = 0; i < nr; ++i) {
        uintptr_t value = relocs[i].kind == 2 ? (uintptr_t)(data_traps + page_size * relocs[i].value + relocs[i].addend)
                        : relocs[i].kind == 1 ? (uintptr_t)(traps + 32 * relocs[i].value)
                        : (uintptr_t)image + relocs[i].value;
        if (relocs[i].kind) {
            uintptr_t resolved = runtime_resolve(names[relocs[i].value], relocs[i].kind == 2);
            if (resolved) {
                value = resolved + relocs[i].addend;
                if (trace_stubs && relocs[i].kind == 1 && !relocs[i].addend) value = trace_stub(relocs[i].value, resolved);
            } else if (native_libc && bindings[relocs[i].value]) {
                uint64_t address=bindings[relocs[i].value];
                if (binding_kinds[relocs[i].value]!=relocs[i].kind || !mapped(segments,ns,address,relocs[i].addend+1)) fail("native export kind/range mismatch");
                value=(uintptr_t)image+address+relocs[i].addend;
                if (relocs[i].kind==1 && !relocs[i].addend) value=runtime_ngs2_trace_bind(names[relocs[i].value],value);
            }
        }
        memcpy(image + relocs[i].target, &value, 8);
    }
    if (check_imports) {
        /* Lists every import the game would stop at, without running it (needs the GPU
         * library: without --cpu-only its symbols are registered above). */
        unsigned char *checked=calloc(import_count ? import_count : 1,1);
        if (!checked) fail("allocation failed");
        uint64_t missing=0;
        for (uint64_t i=0;i<nr;++i) {
            uint64_t index=relocs[i].value;
            if (!relocs[i].kind || checked[index]) continue;
            checked[index]=1;
            if (runtime_resolve(names[index],relocs[i].kind==2) || (native_libc && bindings[index])) continue;
            printf("MISSING: %s (%s)\n",names[index],runtime_import_name(names[index]));
            ++missing;
        }
        printf("Imports: %" PRIu64 " missing\n",missing);
        fflush(NULL);
        _exit(missing ? 1 : 0); /* no destructors: GPU threads are running */
    }
    if (patch_file) apply_patches(patch_file, segments, ns, relocs, nr);
    if (gpu_enabled) install_lua_hook(segments, ns);
#ifdef _WIN32
    if (gpu_enabled) install_bind_guard(segments, ns);
    if (gpu_enabled) install_reinit_lock(segments, ns);
#endif
#ifdef _WIN32
    printf("Guest TCB loads redirected to the TEB TLS slot: %" PRIu64 "\n", patch_tcb_loads(segments, ns));
#endif
    if (isa_table) {
        isa_table->protect_red_zone = red_zone_on;
        IsaReport r = isa_rewrite_apply(isa_table, image, stubs, isa_sets);
        if (r.unsupported_needed) {
            printf("STOP: this CPU lacks %s and %u sites use encodings the rewrite cannot emulate\n", missing, r.unsupported_needed);
            fflush(NULL);
            _exit(20); /* no destructors: GPU threads are running */
        }
        if (forced) printf("ISA: forced rewrite of %u sites (TLG_ISA_REWRITE=%s; %u jmp, %u relocated, %u int3), %u skipped\n",
                           r.rewritten, policy, r.jmp, r.relocated, r.int3, r.skipped);
        else if (isa_sets) printf("ISA: CPU lacks %s: %u sites rewritten (%u jmp, %u relocated, %u int3), %u skipped\n",
                                  missing, r.rewritten, r.jmp, r.relocated, r.int3, r.skipped);
        if (red_zone_on) {
            const uint32_t *st = isa_table->rz_stats;   /* scripts/red_zone.py STATS_FIELDS */
            IsaRedZoneReport z = isa_red_zone_apply(isa_table, image, stubs + stub_area);
            printf("Red zone: %u instructions protected in %u patches (%u short-jump relays), %u patches skipped; "
                   "%u red-zone functions of %u (%u conservative); not protected: %u use rsp, %u control flow, "
                   "%u unrelocatable\n",
                   z.protected_instructions, z.groups, z.short_relays, z.skipped, st[1], st[0], st[2], st[7], st[8],
                   st[10]);
            if (r.int3) printf("Red zone: %u int3 ISA sites trap through the exception handler (not protected)\n", r.int3);
        }
        runtime_set_report_hook(isa_report_hook);
        protect(stubs, stub_area + red_zone_area, 5);
    }
    if (guard_requested) {
        /* The preceding lookup has eax=index, rdx=&table, rcx=table; the invalid path
         * skips directly to the loop increment, before any object locks were acquired. */
        static const unsigned char before[] = {0xc1,0xeb,0x10,0x48,0x89,0x9d,0x08,0xfb,0xff,0xff};
        static const unsigned char increment[] = {0x48,0x8b,0x85,0x00,0xfb,0xff,0xff,0x48,0xff,0xc0};
        static const unsigned char lock_start[] = {0x55,0x48,0x89,0xe5,0x41,0x57,0x41,0x56};
        unsigned char *guard = stubs + stub_area + red_zone_area;
        if (size > 0xc4d314 && !memcmp(image+0xc4cdba,before,sizeof before) &&
            !memcmp(image+0xc4d30a,increment,sizeof increment) &&
            !memcmp(image+0x271980,lock_start,sizeof lock_start) &&
            renderer_guard_install(image+0xc4cdc4,guard,image+0x271980,image+0xc4cdd1,image+0xc4d30a,guard+page_size)) {
            renderer_guard_skips=(uint64_t *)(guard+page_size);
            atexit(renderer_guard_report);
            const char *format_env=getenv("TLG_FORMAT_GUARD");
            if (format_env && !strcmp(format_env,"1")) {
                static const unsigned char after[] = {0x31,0xd2,0x45,0x31,0xf6,0xf7,0xf6,0x39,0xc8};
                static const unsigned char cleanup[] = {0x48,0x83,0xc3,0x08,0x48,0xc7,0xc0,0xff,0xff,0xff,0xff};
                if (size > 0x149a384 && !memcmp(image+0x149a19b,after,sizeof after) &&
                    !memcmp(image+0x149a379,cleanup,sizeof cleanup) &&
                    format_guard_install(image+0x149a193,guard+128,image+0x149a19b,image+0x149a379,guard+page_size+8)) {
                    format_guard_skips=(uint64_t *)(guard+page_size+8);
                    printf("Format guard: zero-byte format uses resource error cleanup (experimental)\n");
                } else printf("Format guard: incompatible image; not applied\n");
            }
            protect(guard,page_size,5);
            printf("Renderer guard: invalid AsyncMap entries will be skipped (TLG_RENDERER_GUARD=0 disables)\n");
#ifdef _WIN32
            const char *monitor=getenv("TLG_RENDERER_GUARD_MONITOR");
            if (monitor && !strcmp(monitor,"1")) {
                HANDLE thread=CreateThread(NULL,0,renderer_guard_monitor,NULL,0,NULL);
                if (thread) CloseHandle(thread);
                else fprintf(stderr,"Renderer guard: monitor could not start (%lu)\n",GetLastError());
            }
#endif
        } else {
            printf("Renderer guard: incompatible image; not applied\n");
        }
    }
    /* After the renderer guard: the two share the lookup at 0xc4cdc4. */
    install_async_guard(segments, ns);
    install_async_guard_more(segments, ns);
    if (gpu_enabled) install_trico_guard(segments, ns);
    protect(traps, round_page((import_count + 1) * 32), 5);
    if (trace_stubs) protect(trace_stubs, round_page((import_count + 1) * TRACE_STUB_SIZE), 5);
    protect(image, round_page(size), 0);
    int executable_entry = 0;
    for (uint64_t i = 0; i < ns; ++i) {
        protect(image + segments[i].address, round_page(segments[i].size), (unsigned)segments[i].flags);
        if ((segments[i].flags & 1) && entry >= segments[i].address && entry - segments[i].address < segments[i].size)
            executable_entry = 1;
    }
    if (!executable_entry) fail("entry is not executable");
    printf("Mapped %" PRIu64 " bytes, %" PRIu64 " segments; applied %" PRIu64 " relocations\n", size, ns, nr);
    if (native_libc) {
        for (uint64_t m=0;m<module_count;++m) {
            int init_executable=0;
            for (uint64_t i=0;i<ns;++i)
                if ((segments[i].flags&1) && modules[m].init>=segments[i].address && modules[m].init-segments[i].address<segments[i].size) init_executable=1;
            if (!init_executable) fail("module init is not executable");
            if (modules[m].tls_module)
                runtime_set_module_tls(modules[m].tls_module,image+modules[m].tls_address,modules[m].tls_filesz,modules[m].tls_memsz);
        }
        runtime_set_main_tls(image+main_tls[0],main_tls[1],main_tls[2],main_tls[3]);
        runtime_thread_attach_main();
        runtime_set_procparam(image+procparam);
        /* Dependencies start in link order (libc first), as the PS4 dynamic linker does. */
        for (uint64_t m=0;m<module_count;++m) {
            printf("Starting linked module %" PRIu64 " at image offset 0x%" PRIx64 "; native bindings=%" PRIu64 "\n",m,modules[m].init,nb);
            typedef int (ABI *ModuleInit)(uint64_t,void *,void *);
            int result=((ModuleInit)(image+modules[m].init))(0,NULL,NULL);
            printf("Module %" PRIu64 " initializer returned %d\n",m,result);
            if (result) fail("module initializer failed");
        }
    }
    {   /* TLG_FREEZE_REPORT_SECONDS (default 10, 0 = off): no new frame for that long writes
         * every thread's wait, RIP and frames to the log (runtime_freeze.c). Needs the GPU. */
        const char *freeze = getenv("TLG_FREEZE_REPORT_SECONDS");
        unsigned seconds = freeze && *freeze ? (unsigned)strtoul(freeze, NULL, 10) : 10;
        runtime_freeze_start((uintptr_t)image, round_page(size) + stub_area + red_zone_area, gpu_enabled ? seconds : 0);
    }
    printf("Entering original x86-64 code at guest offset 0x%" PRIx64 "\n", entry);
    entered_game=1;
    struct { uint64_t argc; const char *argv[2]; } params = {1, {"/app0/eboot.bin", NULL}};
#ifdef _WIN32
    typedef void (ABI *Entry)(void *, void (ABI *)(void));
    ((Entry)(image + entry))(&params, guest_exit);
#else
    /* The guest main thread runs on a stack below 1 TiB like PS4 stacks. */
    enum { MAIN_STACK=8*1024*1024 };
    unsigned char *stack=runtime_low_map(MAIN_STACK,PROT_READ|PROT_WRITE);
    if (!stack) fail("cannot allocate guest main stack");
    clobber_thread_init();
    enter_on_stack(image+entry,&params,(void *)guest_exit,stack+MAIN_STACK-64);
#endif
    fail("entry unexpectedly returned");
}
