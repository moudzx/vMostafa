/*
 * The list of system calls that a VM process may use. Everything that is not
 * in it fails with "not permitted". What only an attacker would try ends the
 * process at once.
 */
#define _GNU_SOURCE
#include "sandbox.h"
#include "vm.h"

#include <errno.h>
#include <linux/audit.h>
#include <linux/capability.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sched.h>
#include <stddef.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

#if defined(__SANITIZE_ADDRESS__)
#define CHECKED_BUILD 1                      /* looks for leaks with ptrace */
#else
#define CHECKED_BUILD 0
#endif

static const unsigned allowed[] = {
    /* files */
    SYS_read, SYS_write, SYS_readv, SYS_writev, SYS_pread64, SYS_pwrite64,
    SYS_preadv, SYS_pwritev, SYS_open, SYS_openat, SYS_close, SYS_close_range,
    SYS_lseek, SYS_stat, SYS_fstat, SYS_lstat, SYS_newfstatat, SYS_statx,
    SYS_access, SYS_faccessat, SYS_faccessat2, SYS_fcntl, SYS_flock, SYS_fsync,
    SYS_fdatasync, SYS_ftruncate, SYS_fallocate, SYS_fadvise64, SYS_rename,
    SYS_renameat, SYS_renameat2, SYS_link, SYS_linkat, SYS_unlink,
    SYS_unlinkat, SYS_chmod, SYS_fchmod, SYS_readlink, SYS_readlinkat,
    SYS_getcwd, SYS_dup, SYS_dup2, SYS_dup3, SYS_pipe2, SYS_copy_file_range,
    SYS_io_uring_setup, SYS_io_uring_enter, SYS_io_uring_register,
    /* memory and threads */
    SYS_mmap, SYS_munmap, SYS_mprotect, SYS_mremap, SYS_madvise, SYS_brk,
    SYS_futex, SYS_set_robust_list, SYS_get_robust_list, SYS_rseq,
    SYS_sched_yield, SYS_sched_getaffinity, SYS_membarrier, SYS_exit,
    SYS_exit_group, SYS_getpid, SYS_getppid, SYS_gettid, SYS_tgkill,
    SYS_getuid, SYS_geteuid, SYS_getgid, SYS_getegid, SYS_arch_prctl,
    SYS_prctl, SYS_capset, SYS_uname, SYS_sysinfo, SYS_getrlimit,
    SYS_prlimit64, SYS_getrusage, SYS_getrandom,
    /* signals and time */
    SYS_rt_sigaction, SYS_rt_sigprocmask, SYS_rt_sigreturn,
    SYS_rt_sigtimedwait, SYS_rt_sigpending, SYS_rt_sigsuspend, SYS_sigaltstack,
    SYS_restart_syscall, SYS_clock_gettime, SYS_clock_getres,
    SYS_clock_nanosleep, SYS_nanosleep, SYS_gettimeofday, SYS_time, SYS_alarm,
    SYS_timer_create, SYS_timer_settime, SYS_timer_gettime,
    SYS_timer_getoverrun, SYS_timer_delete,
    /* waiting and connections */
    SYS_poll, SYS_ppoll, SYS_select, SYS_pselect6, SYS_eventfd2, SYS_connect,
    SYS_accept, SYS_accept4, SYS_bind, SYS_listen, SYS_sendto, SYS_recvfrom,
    SYS_sendmsg, SYS_recvmsg, SYS_shutdown, SYS_getsockname, SYS_getpeername,
    SYS_setsockopt, SYS_getsockopt,
#ifdef VMM_FAULTS
    SYS_kill,                                /* these tests end processes */
#endif
};

/* A VM process never does any of this. */
static const unsigned deadly[] = {
    SYS_execve, SYS_execveat, SYS_fork, SYS_vfork, SYS_ptrace,
    SYS_process_vm_readv, SYS_process_vm_writev, SYS_mount, SYS_umount2,
    SYS_pivot_root, SYS_chroot, SYS_setns, SYS_unshare, SYS_bpf,
    SYS_init_module, SYS_finit_module, SYS_kexec_load, SYS_setuid, SYS_setgid,
    SYS_setreuid, SYS_setresuid, SYS_perf_event_open, SYS_userfaultfd,
    SYS_keyctl, SYS_add_key, SYS_request_key,
};
#define COUNT(list) (sizeof list / sizeof list[0])

#define FIELD(name) offsetof(struct seccomp_data, name)
#define LOAD(at)      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (at))
#define SAME(v, t, f) BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (v), (t), (f))
#define RETURN(what)  BPF_STMT(BPF_RET | BPF_K, (what))
#define ALLOW         RETURN(SECCOMP_RET_ALLOW)
#define KILL          RETURN(SECCOMP_RET_KILL_PROCESS)
#define ERROR(number) RETURN(SECCOMP_RET_ERRNO | (number))

int sandbox_enter(void)
{
    /* First what happens most often: each exit of the guest is an ioctl. */
    static const struct sock_filter head[] = {
        LOAD(FIELD(arch)),
        SAME(AUDIT_ARCH_X86_64, 1, 0),
        KILL,
        LOAD(FIELD(nr)),
        SAME(SYS_ioctl, 0, 5),
        /* Nobody may type commands into the user's terminal. */
        LOAD(FIELD(args[1])),
        SAME(TIOCSTI, 2, 0),
        SAME(0x541C /* TIOCLINUX */, 1, 0),
        ALLOW,
        KILL,
        /* A new thread is fine, a new process is not. */
        SAME(SYS_clone, 0, 4),
        LOAD(FIELD(args[0])),
        BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, CLONE_THREAD, 0, 1),
        ALLOW,
        KILL,
        /* It has its flags in memory, where a filter cannot look. Then the C
         * library uses the old one. */
        SAME(SYS_clone3, 0, 1),
        ERROR(ENOSYS),
        SAME(SYS_socket, 1, 0),
        SAME(SYS_socketpair, 0, 5),
        LOAD(FIELD(args[0])),
        SAME(AF_UNIX, 1, 0),
        SAME(AF_INET, 0, 1),
        ALLOW,
        ERROR(EAFNOSUPPORT),
    };
    struct sock_filter code[COUNT(head) + 2 * COUNT(allowed) +
                            2 * COUNT(deadly) + 1];
    unsigned n = COUNT(head);
    if (CHECKED_BUILD)
        return 0;
    memcpy(code, head, sizeof head);
    for (unsigned i = 0; i < COUNT(allowed); i++) {
        code[n++] = (struct sock_filter)SAME(allowed[i], 0, 1);
        code[n++] = (struct sock_filter)ALLOW;
    }
    for (unsigned i = 0; i < COUNT(deadly); i++) {
        code[n++] = (struct sock_filter)SAME(deadly[i], 0, 1);
        code[n++] = (struct sock_filter)KILL;
    }
    code[n++] = (struct sock_filter)ERROR(EPERM);
    struct sock_fprog program = { (unsigned short)n, code };
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0 ||
        prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program) < 0) {
        error_msg("cannot limit the system calls: %s", strerror(errno));
        return -1;
    }
    return 0;
}

void sandbox_drop_root(void)
{
    struct __user_cap_header_struct head = { _LINUX_CAPABILITY_VERSION_3, 0 };
    struct __user_cap_data_struct none[2];
    memset(none, 0, sizeof none);
    if (geteuid() == 0 && syscall(SYS_capset, &head, none) < 0)
        error_msg("cannot give up the rights of root: %s", strerror(errno));
}
