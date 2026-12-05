/* PSCord - installs the Game Base Hermes hook into SceShellUI.
 * Copyright (C) 2026 Desstann
 * SPDX-License-Identifier: MIT
 *
 * The ptrace/gadget helpers follow ps5-discord-ng's src/main.c (MIT, Copyright
 * (c) 2026 geodox) and this project's payload/party-audio-pump.c.
 */
#include "gamebase/gamebase_install.h"

#include "gamebase/hermes_ui.h"
#include "gamebase/kmem_lock.h"
#include "stream/stream_log.h"

#include <machine/reg.h>
#include <ps5/kernel.h>
#include <ps5/mdbg.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <unistd.h>

#define KP_PID_OFF 72

static int sys_ptrace(int req, pid_t pid, caddr_t addr, int data)
{
    uint8_t priv[16];
    memset(priv, 0xff, sizeof(priv));
    uint8_t caps[16];
    const pid_t me = getpid();
    int ret = -1;
    /* The whole sequence is locked: another thread's kernel read/write saves
     * and restores the same process credentials. */
    kmem_lock();
    const uint64_t authid = kernel_get_ucred_authid(me);
    if (authid && !kernel_get_ucred_caps(me, caps))
    {
        if (!kernel_set_ucred_authid(me, 0x4800000000010003L) && !kernel_set_ucred_caps(me, priv))
        {
            ret = (int)__syscall(SYS_ptrace, req, pid, addr, data);
        }
        kernel_set_ucred_authid(me, authid);
        kernel_set_ucred_caps(me, caps);
    }
    kmem_unlock();
    return ret;
}

static int ptg(pid_t pid, struct reg *r)
{
    return sys_ptrace(PT_GETREGS, pid, (caddr_t)r, 0);
}

static int pts(pid_t pid, struct reg *r)
{
    return sys_ptrace(PT_SETREGS, pid, (caddr_t)r, 0);
}

static int remote_read(pid_t pid, uintptr_t addr, void *buf, size_t len)
{
    return mdbg_copyout(pid, (intptr_t)addr, buf, len);
}

static int remote_write_attached(pid_t pid, uintptr_t addr, const void *buf, size_t len)
{
    struct ptrace_io_desc io = {0};
    io.piod_op = PIOD_WRITE_D;
    io.piod_offs = (void *)addr;
    io.piod_addr = (void *)buf;
    io.piod_len = len;
    return sys_ptrace(PT_IO, pid, (caddr_t)&io, 0);
}

/* Write while the hook spins in a running SceShellUI. PT_IO would stop the
 * process (and attach is exactly what the cave must never see), so use the
 * kernel-side copy. One page at a time keeps its multi-page clamp honest. */
static int remote_write_live(pid_t pid, uintptr_t addr, const void *buf, size_t len)
{
    const uint8_t *src = (const uint8_t *)buf;
    while (len)
    {
        size_t n = 0x1000u - (addr & 0xfffu);
        if (n > len)
        {
            n = len;
        }
        if (kernel_proc_copyin(pid, src, (intptr_t)addr, n) != 0)
        {
            return -1;
        }
        addr += n;
        src += n;
        len -= n;
    }
    return 0;
}

static uintptr_t gadget_of(pid_t pid)
{
    intptr_t a = kernel_dynlib_resolve(pid, 0x1, "HoLVWNanBBc");
    if (!a)
    {
        a = kernel_dynlib_resolve(pid, 0x2001, "HoLVWNanBBc");
    }
    return a ? (uintptr_t)a + 0xa : 0;
}

static int remote_syscall(pid_t pid, uintptr_t gadget, uint64_t sn, uint64_t a0, uint64_t a1,
                          uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t *ret)
{
    struct reg bak, jmp;
    if (ptg(pid, &bak))
    {
        return -1;
    }
    jmp = bak;
    jmp.r_rax = (int64_t)sn;
    jmp.r_rdi = a0;
    jmp.r_rsi = a1;
    jmp.r_rdx = a2;
    jmp.r_r10 = a3;
    jmp.r_r8 = a4;
    jmp.r_r9 = a5;
    jmp.r_rip = (int64_t)gadget;
    if (pts(pid, &jmp))
    {
        return -1;
    }
    int rc = -1;
    for (int i = 0; i < 1000; i++)
    {
        if (sys_ptrace(PT_STEP, pid, (caddr_t)1, 0))
        {
            break;
        }
        if (waitpid(pid, 0, 0) == -1)
        {
            break;
        }
        if (ptg(pid, &jmp))
        {
            break;
        }
        if ((uint64_t)jmp.r_rsp > (uint64_t)bak.r_rsp)
        {
            *ret = (uint64_t)jmp.r_rax;
            rc = 0;
            break;
        }
    }
    if (pts(pid, &bak))
    {
        rc = -1;
    }
    return rc;
}

static uintptr_t remote_mmap_rwx(pid_t pid, uintptr_t gadget, size_t len)
{
    uint64_t ret = 0;
    int rc = remote_syscall(pid, gadget, 477 /* SYS_mmap */, 0, len, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, (uint64_t)-1, 0, &ret);
    if (rc || ret == (uint64_t)MAP_FAILED || !ret)
    {
        slog("[gamebase] remote mmap(%zu) failed rc=%d ret=%#lx\n", len, rc, (unsigned long)ret);
        return 0;
    }
    if (kernel_mprotect(pid, (intptr_t)ret, len, PROT_READ | PROT_WRITE | PROT_EXEC))
    {
        slog("[gamebase] mprotect RWX @%#lx failed\n", (unsigned long)ret);
        return 0;
    }
    return (uintptr_t)ret;
}

/* The fork's waitpid() can block forever on a wedged target; poll the regs as
 * the audio pump does so a failed attach can never hang the daemon. */
static int pt_attach(pid_t pid)
{
    if (sys_ptrace(PT_ATTACH, pid, 0, 0) != 0)
    {
        return -1;
    }
    for (int i = 0; i < 100; ++i)
    {
        int status = 0;
        const pid_t w = waitpid(pid, &status, WUNTRACED | WNOHANG);
        if (w == pid)
        {
            return 0;
        }
        struct reg probe;
        if (ptg(pid, &probe) != -1)
        {
            return 0;
        }
        usleep(10 * 1000);
    }
    sys_ptrace(PT_DETACH, pid, 0, 0);
    return -1;
}

int gamebase_install(pid_t shell_pid)
{
    if (pt_attach(shell_pid) != 0)
    {
        slog("[gamebase] PT_ATTACH pid=%d failed\n", (int)shell_pid);
        return -1;
    }
    const uintptr_t gadget = gadget_of(shell_pid);
    int rc = -1;
    if (!gadget)
    {
        slog("[gamebase] kernel syscall gadget not found in pid=%d\n", (int)shell_pid);
    }
    else
    {
        rc = hermes_ui_install(shell_pid, gadget, remote_mmap_rwx, remote_read,
                               remote_write_attached);
    }
    sys_ptrace(PT_DETACH, shell_pid, 0, 0);
    return rc;
}

void gamebase_poll(pid_t shell_pid)
{
    hermes_ui_poll(shell_pid, remote_read, remote_write_live);
}

void gamebase_reset(void)
{
    hermes_ui_reset();
}
