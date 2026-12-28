/* SPDX-License-Identifier: BSD-3-Clause */

#define _GNU_SOURCE /* struct clone_args */

#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>

#include <uk/arch/ctx.h>
#include <uk/arch/time.h>
#include <uk/atomic.h>
#include <uk/essentials.h>
#include <uk/lcpu.h>
#include <uk/plat/time.h>
#include <uk/process.h>
#include <uk/sched.h>
#include <uk/syscall.h>
#include <uk/test.h>
#include <uk/vmem/process.h>

#include "../process.h"
#include "vas_process.h"

#define FORK_STACK_SIZE		(4 * UK_PAGING_PAGE_SIZE)
#define FORK_TLS_SIZE		256
#define FORK_EXIT_STATUS	42

/* Not every configuration can copy the state of the file systems */
#define FORK_FLAGS		(CLONE_FS | CLONE_FILES)

#if CONFIG_LIBPOSIX_MMAP_SYSV_SHM
/* The layout of struct shmid_ds, which is only read in part */
struct fork_shm_status {
	__u8 prefix[84];
	__s32 lpid;
	__u64 nattch;
	__u8 reserved[16];
};
#endif

/* The private memory of the test process */
struct fork_mem {
	__u8 stack[2][FORK_STACK_SIZE];
	__u8 tls[FORK_TLS_SIZE] __align(16);
	__u32 word;
	pid_t parent_tid;
	pid_t child_tid;
#if CONFIG_LIBPOSIX_MMAP_SYSV_SHM
	struct fork_shm_status shm_status;
#endif
};

#define FORK_MEM_LEN	ALIGN_UP(sizeof(struct fork_mem), UK_PAGING_PAGE_SIZE)

static struct fork_mem *const fork_mem = (struct fork_mem *)UK_VAS_PROCESS_BASE;

/* A shared mapping next to it */
static __u32 *const fork_shared = (__u32 *)(UK_VAS_PROCESS_BASE + FORK_MEM_LEN);

/* Kernel memory, which the test processes share with the test */
static struct {
	/* Parent */
	pid_t pid;
	pid_t waited;
	int status;
	bool zombie_has_vas;
	__u32 word;
	__u32 shared;
	pid_t parent_tid;
	pid_t child_tid;
	/* Child */
	void (*child_fn)(void);
	__uptr sp;
	__uptr tlsp;
	__u32 child_word;
	__u32 child_shared;
	pid_t child_parent_tid;
	pid_t child_child_tid;
	/* Break of the parent and of the child */
	__u8 *brk;
	__u8 *child_brk;
} fork_test;

static __u8 fork_env_buf[ALIGN_UP(UKARCH_EXECENV_SIZE,
				  UKARCH_EXECENV_END_ALIGN)]
			__align(UKARCH_EXECENV_END_ALIGN);

static inline __uptr fork_stack_top(unsigned int i)
{
	return (__uptr)fork_mem->stack[i] + FORK_STACK_SIZE;
}

static void __noreturn fork_child_finish(long arg __unused)
{
	if (fork_test.child_fn)
		fork_test.child_fn();
	uk_syscall_r_exit_group(FORK_EXIT_STATUS);
	UK_BUG(); /* noreturn */
}

/* Continues in place of a system call that returns to private memory */
static void __noreturn fork_child_entry(void)
{
	__u32 local;

	fork_test.tlsp = uk_lcpu_tlsp_get();
	fork_test.sp = (__uptr)&local;
	fork_test.child_word = uk_load_n(&fork_mem->word);
	fork_test.child_parent_tid = uk_load_n(&fork_mem->parent_tid);
	fork_test.child_child_tid = uk_load_n(&fork_mem->child_tid);
	uk_store_n(&fork_mem->word, 2);
	fork_test.child_shared = uk_load_n(fork_shared);
	uk_store_n(fork_shared, 2);

	vas_process_enter_kernel(fork_child_finish);
}

/* Describe a caller of clone() with the given stack and TLS pointers */
static struct ukarch_execenv *fork_env(__uptr sp, __uptr tlsp)
{
	struct ukarch_execenv *env;

	env = (struct ukarch_execenv *)(fork_env_buf + sizeof(fork_env_buf) -
					UKARCH_EXECENV_SIZE);
	vas_process_env_init(env, fork_child_entry, sp, tlsp);
	return env;
}

/* The same with a stack and TLS in private memory */
static struct ukarch_execenv *fork_private_env(void)
{
	return fork_env(fork_stack_top(0),
			(__uptr)&fork_mem->tls[FORK_TLS_SIZE / 2]);
}

static unsigned int fork_count_children(void)
{
	struct posix_process *process = uk_pprocess_current(), *child, *next;
	unsigned int children = 0;

	uk_pprocess_foreach_child(process, child, next)
		children++;
	return children;
}

static int fork_vas_create(struct uk_vas **out)
{
	__vaddr_t shared = (__vaddr_t)fork_shared;
	__vaddr_t vaddr = (__vaddr_t)fork_mem;
	int rc;

	rc = uk_vas_create_process(uk_vas_get_kernel()->a, out);
	if (rc)
		return rc;
	rc = uk_vma_map(*out, &vaddr, FORK_MEM_LEN,
			UK_PAGING_PAGE_ATTR_PROT_RW, 0, NULL,
			&uk_vma_cow_anon_ops, NULL);
	if (!rc)
		rc = uk_vma_map(*out, &shared, UK_PAGING_PAGE_SIZE,
				UK_PAGING_PAGE_ATTR_PROT_RW, 0, NULL,
				&uk_vma_shared_anon_ops, NULL);
	if (rc)
		uk_vas_put(*out);
	return rc;
}

/* Run the function in a new process and return its exit status */
static int fork_process_run(uk_thread_fn0_t fn, void (*child_fn)(void))
{
	struct uk_vas *vas;
	int status = 0;
	pid_t pid, rc;

	memset(&fork_test, 0, sizeof(fork_test));
	fork_test.child_fn = child_fn;
	rc = fork_vas_create(&vas);
	if (rc)
		return rc;
	pid = vas_process_start(vas, fn);
	uk_vas_put(vas);
	if (pid < 0)
		return pid;
	rc = uk_syscall_r_wait4(pid, (long)&status, 0, 0);
	if (rc != pid)
		return -ECHILD;
	return WIFEXITED(status) ? WEXITSTATUS(status) : -EINTR;
}

static void __noreturn fork_process_exit(void)
{
	uk_syscall_r_exit_group(0);
	UK_BUG(); /* noreturn */
}

/* Check the child after its exit, before its exit status is collected */
static bool fork_zombie_has_vas(pid_t pid)
{
	struct posix_process *process = uk_pprocess_current(), *child, *next;
	siginfo_t si;

	if (uk_syscall_r_waitid(P_ALL, 0, (long)&si, WEXITED | WNOWAIT, 0) < 0)
		return true;
	uk_pprocess_foreach_child(process, child, next)
		if (child->pid == pid)
			return child->state == POSIX_PROCESS_RUNNING ||
			       child->vas;
	return true;
}

static void fork_process_wait(void)
{
	if (fork_test.pid > 0) {
		fork_test.zombie_has_vas = fork_zombie_has_vas(fork_test.pid);
		fork_test.waited = uk_syscall_r_wait4(fork_test.pid,
						      (long)&fork_test.status,
						      0, 0);
	}
	fork_test.word = uk_load_n(&fork_mem->word);
	fork_test.shared = uk_load_n(fork_shared);
	fork_test.parent_tid = uk_load_n(&fork_mem->parent_tid);
	fork_test.child_tid = uk_load_n(&fork_mem->child_tid);
}

static void __noreturn fork_copy_memory(void)
{
	struct clone_args args = {
		.flags = FORK_FLAGS | CLONE_PARENT_SETTID | CLONE_CHILD_SETTID,
		.parent_tid = (__uptr)&fork_mem->parent_tid,
		.child_tid = (__uptr)&fork_mem->child_tid,
		.exit_signal = SIGCHLD,
		.tls = (__uptr)&fork_test, /* ignored without CLONE_SETTLS */
	};

	uk_store_n(&fork_mem->word, 1);
	uk_store_n(fork_shared, 1);
	fork_test.pid = uk_clone(&args, sizeof(args), fork_private_env());
	uk_store_n(&fork_mem->word, 3);
	fork_process_wait();
	fork_process_exit();
}

UK_TESTCASE(posix_fork, child_gets_copy_of_memory)
{
	unsigned int children;
	int rc;

	children = fork_count_children();
	rc = fork_process_run(fork_copy_memory, NULL);
	UK_TEST_EXPECT_ZERO(rc);
	UK_TEST_EXPECT(fork_test.pid > 0);
	UK_TEST_EXPECT_SNUM_EQ(fork_test.waited, fork_test.pid);
	UK_TEST_EXPECT(WIFEXITED(fork_test.status));
	UK_TEST_EXPECT_SNUM_EQ(WEXITSTATUS(fork_test.status),
			       FORK_EXIT_STATUS);

	/* The memory is not kept until the exit status is collected */
	UK_TEST_EXPECT(!fork_test.zombie_has_vas);

	/* The child continues with the stack and the TLS of its parent */
	UK_TEST_EXPECT(fork_test.sp > (__uptr)fork_mem->stack[0] &&
		       fork_test.sp < fork_stack_top(0));
	UK_TEST_EXPECT_SNUM_EQ(fork_test.tlsp,
			       (__uptr)&fork_mem->tls[FORK_TLS_SIZE / 2]);

	/* Neither of them sees what the other one writes */
	UK_TEST_EXPECT_SNUM_EQ(fork_test.child_word, 1);
	UK_TEST_EXPECT_SNUM_EQ(fork_test.word, 3);
	UK_TEST_EXPECT_SNUM_EQ(fork_test.child_child_tid, fork_test.pid);
	UK_TEST_EXPECT_SNUM_EQ(fork_test.child_parent_tid, 0);
	UK_TEST_EXPECT_SNUM_EQ(fork_test.child_tid, 0);
	UK_TEST_EXPECT_SNUM_EQ(fork_test.parent_tid, fork_test.pid);

	/* A shared mapping stays shared */
	UK_TEST_EXPECT_SNUM_EQ(fork_test.child_shared, 1);
	UK_TEST_EXPECT_SNUM_EQ(fork_test.shared, 2);
	UK_TEST_EXPECT_SNUM_EQ(fork_count_children(), children);
}

static void __noreturn fork_share_memory(void)
{
	struct clone_args args = {
		.flags = FORK_FLAGS | CLONE_VM,
		.stack = fork_stack_top(1) - sizeof(__uptr) * 2,
		.exit_signal = SIGCHLD,
	};

#if CONFIG_ARCH_X86_64
	args.stack -= sizeof(__uptr);
#endif /* CONFIG_ARCH_X86_64 */
	uk_store_n(&fork_mem->word, 1);
	fork_test.pid = uk_clone(&args, sizeof(args), fork_private_env());
	fork_process_wait();
	fork_process_exit();
}

UK_TESTCASE(posix_fork, process_shares_address_space)
{
	int rc;

	rc = fork_process_run(fork_share_memory, NULL);
	UK_TEST_EXPECT_ZERO(rc);
	UK_TEST_EXPECT(fork_test.pid > 0);
	UK_TEST_EXPECT_SNUM_EQ(fork_test.waited, fork_test.pid);
	UK_TEST_EXPECT(fork_test.sp > (__uptr)fork_mem->stack[1] &&
		       fork_test.sp < fork_stack_top(1));
	UK_TEST_EXPECT_SNUM_EQ(fork_test.child_word, 1);
	UK_TEST_EXPECT_SNUM_EQ(fork_test.word, 2);
}

static int fork_try(__u64 flags, struct ukarch_execenv *env)
{
	struct clone_args args = {
		.flags = FORK_FLAGS | flags,
		.exit_signal = SIGCHLD,
	};

	return uk_clone(&args, sizeof(args), env);
}

#if CONFIG_LIBPOSIX_MMAP_SYSV_SHM
#define FORK_SHM_KEY		57
#define FORK_IPC_CREAT		01000
#define FORK_IPC_EXCL		02000
#define FORK_IPC_RMID		0
#define FORK_IPC_STAT		2
#define FORK_SHM_RDONLY		010000

static struct {
	int id;
	__u32 *writer;
	__u32 *reader;
	bool created;
	bool attached;
	bool whole;
	bool rollback;
	bool inherited;
	bool child_released;
	bool marked;
	bool retired;
} fork_shm;

static long fork_shm_read_status(void)
{
	return uk_syscall_r_shmctl(fork_shm.id, FORK_IPC_STAT,
				  (long)&fork_mem->shm_status);
}

static bool fork_shm_count(__u64 count)
{
	return !fork_shm_read_status() && fork_mem->shm_status.nattch == count;
}

/* The attachments of a child are released shortly after waitpid() */
static bool fork_shm_wait_for_release(void)
{
	const __nsec end = ukplat_monotonic_clock() +
			   ukarch_time_sec_to_nsec(1);

	while (!fork_shm_count(2)) {
		if (ukplat_monotonic_clock() >= end)
			return false;
		uk_sched_thread_sleep(ukarch_time_msec_to_nsec(1));
	}
	return fork_mem->shm_status.lpid > 0;
}

static void fork_shm_child(void)
{
	fork_shm.inherited = fork_shm_count(4) &&
			     uk_load_n(fork_shm.reader) == 1;
	uk_store_n(fork_shm.writer, 2);
}

static void __noreturn fork_shm_parent(void)
{
	const size_t size = UK_PAGING_PAGE_SIZE + 15;
	const int flags = FORK_IPC_CREAT | FORK_IPC_EXCL | 0600;
	long writer, reader, rem, det, status, prot;

	fork_shm.id = uk_syscall_r_shmget(FORK_SHM_KEY, size, flags);
	if (fork_shm.id < 0)
		fork_process_exit();

	fork_shm.created = fork_shm_count(0) &&
		uk_syscall_r_shmget(FORK_SHM_KEY, 0, 0) == fork_shm.id &&
		uk_syscall_r_shmctl(fork_shm.id, FORK_IPC_STAT, 1) == -EFAULT;
	writer = uk_syscall_r_shmat(fork_shm.id, 0, 0);
	reader = uk_syscall_r_shmat(fork_shm.id, 0, FORK_SHM_RDONLY);
	if (writer > 0 && reader > 0 && writer != reader) {
		fork_shm.writer = (__u32 *)writer;
		fork_shm.reader = (__u32 *)reader;
		prot = uk_syscall_r_mprotect(reader, 2 * UK_PAGING_PAGE_SIZE,
					     PROT_READ | PROT_WRITE);
		fork_shm.attached = fork_shm_count(2) &&
			!uk_load_n(fork_shm.writer) && prot == -EACCES;
		fork_shm.whole =
			uk_syscall_r_munmap(reader, UK_PAGING_PAGE_SIZE) ==
			-EPERM &&
			uk_syscall_r_mprotect(writer, UK_PAGING_PAGE_SIZE,
					      PROT_READ) == -EPERM &&
			fork_shm_count(2);
		uk_store_n(fork_shm.writer, 1);
		fork_shm.rollback = fork_try(CLONE_NEWNS, fork_private_env()) ==
				    -ENOTSUP && fork_shm_count(2);
		fork_test.pid = fork_try(0, fork_private_env());
		fork_process_wait();
		fork_shm.child_released = fork_test.pid > 0 &&
			fork_test.waited == fork_test.pid &&
			WIFEXITED(fork_test.status) &&
			WEXITSTATUS(fork_test.status) == FORK_EXIT_STATUS &&
			fork_shm_wait_for_release() &&
			uk_load_n(fork_shm.reader) == 2;
	}

	rem = uk_syscall_r_shmctl(fork_shm.id, FORK_IPC_RMID, 0);
	fork_shm.marked = !rem && fork_shm_count(2) &&
		uk_syscall_r_shmget(FORK_SHM_KEY, 0, 0) == -ENOENT;
	if (reader > 0)
		uk_syscall_r_shmdt(reader);
	det = writer > 0 ? uk_syscall_r_shmdt(writer) : -EINVAL;
	status = uk_syscall_r_shmctl(fork_shm.id, FORK_IPC_STAT,
				     (long)&fork_mem->shm_status);
	fork_shm.retired = !det && status == -EINVAL;
	fork_process_exit();
}

UK_TESTCASE(posix_fork, system_v_shared_memory)
{
	int ret;

	memset(&fork_shm, 0, sizeof(fork_shm));
	ret = fork_process_run(fork_shm_parent, fork_shm_child);
	UK_TEST_EXPECT_ZERO(ret);
	UK_TEST_EXPECT(fork_shm.created);
	UK_TEST_EXPECT(fork_shm.attached);
	UK_TEST_EXPECT(fork_shm.whole);
	UK_TEST_EXPECT(fork_shm.rollback);
	UK_TEST_EXPECT(fork_shm.inherited);
	UK_TEST_EXPECT(fork_shm.child_released);
	UK_TEST_EXPECT(fork_shm.marked);
	UK_TEST_EXPECT(fork_shm.retired);
}
#endif /* CONFIG_LIBPOSIX_MMAP_SYSV_SHM */

static int fork_rejected[6];

static void __noreturn fork_reject(void)
{
	__uptr tlsp = (__uptr)&fork_mem->tls[FORK_TLS_SIZE / 2];
	__uptr kernel = ALIGN_DOWN((__uptr)__builtin_frame_address(0), 16);
	int *rc = fork_rejected;

	uk_store_n(&fork_mem->word, 1);
	*rc++ = fork_try(0, fork_env(kernel, tlsp));
	*rc++ = fork_try(0, fork_env(fork_stack_top(0), kernel));
	*rc++ = fork_try(CLONE_VFORK, fork_private_env());
	*rc++ = fork_try(CLONE_SIGHAND, fork_private_env());
	*rc++ = fork_try(CLONE_THREAD, fork_private_env());
	/* Fails after the address space was copied */
	*rc++ = fork_try(CLONE_NEWNS, fork_private_env());
	fork_test.pid = fork_count_children();
	uk_store_n(&fork_mem->word, uk_load_n(&fork_mem->word) + 1);
	fork_test.word = uk_load_n(&fork_mem->word);
	fork_process_exit();
}

UK_TESTCASE(posix_fork, reject_shared_state)
{
	unsigned int children;
	int rc;

	/* This process runs in the kernel address space */
	children = fork_count_children();
	rc = fork_try(0, fork_private_env());
	UK_TEST_EXPECT_SNUM_EQ(rc, -ENOTSUP);
	UK_TEST_EXPECT_SNUM_EQ(fork_count_children(), children);

	rc = fork_process_run(fork_reject, NULL);
	UK_TEST_EXPECT_ZERO(rc);
	UK_TEST_EXPECT_SNUM_EQ(fork_rejected[0], -ENOTSUP);
	UK_TEST_EXPECT_SNUM_EQ(fork_rejected[1], -ENOTSUP);
	UK_TEST_EXPECT_SNUM_EQ(fork_rejected[2], -ENOTSUP);
	UK_TEST_EXPECT_SNUM_EQ(fork_rejected[3], -EINVAL);
	UK_TEST_EXPECT_SNUM_EQ(fork_rejected[4], -EINVAL);
	UK_TEST_EXPECT_SNUM_EQ(fork_rejected[5], -ENOTSUP);
	UK_TEST_EXPECT_SNUM_EQ(fork_test.pid, 0);
	UK_TEST_EXPECT_SNUM_EQ(fork_test.word, 2);
}

#if CONFIG_LIBPOSIX_PROCESS_BRK
static __u8 *fork_brk(__u8 *addr)
{
	return (__u8 *)uk_syscall_r_brk((long)addr);
}

static void fork_child_brk(void)
{
	__u8 *brk = fork_brk(NULL);

	/* Continue at the break of the parent with its data */
	if (brk != fork_test.brk || uk_load_n(brk - 1) != 1)
		return;
	uk_store_n(brk - 1, 2);
	fork_test.child_brk = fork_brk(brk + 16);
}

static void __noreturn fork_copy_break(void)
{
	__u8 *brk = fork_brk(NULL);

	fork_test.brk = fork_brk(brk + 16);
	uk_store_n(fork_test.brk - 1, 1);
	fork_test.pid = fork_try(0, fork_private_env());
	fork_process_wait();
	fork_test.word = uk_load_n(fork_test.brk - 1);
	fork_test.brk = fork_brk(NULL);
	fork_process_exit();
}

UK_TESTCASE(posix_fork, child_has_its_own_break)
{
	int rc;

	rc = fork_process_run(fork_copy_break, fork_child_brk);
	UK_TEST_EXPECT_ZERO(rc);
	UK_TEST_EXPECT(fork_test.pid > 0);
	UK_TEST_EXPECT_SNUM_EQ(fork_test.word, 1);
	UK_TEST_EXPECT_NOT_NULL(fork_test.child_brk);
	UK_TEST_EXPECT_PTR_EQ(fork_test.child_brk, fork_test.brk + 16);
}
#endif /* CONFIG_LIBPOSIX_PROCESS_BRK */

uk_testsuite_register(posix_fork, NULL);
