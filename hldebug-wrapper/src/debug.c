/*
 * Copyright (C)2005-2016 Haxe Foundation
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */
#include <hl.h>
#if defined(HL_LINUX) && (defined(__i386__) || defined(__x86_64__))
#	include <sys/ptrace.h>
#	include <sys/wait.h>
#	include <sys/user.h>
#	include <signal.h>
#	include <errno.h>
#	include <unistd.h> // pread, pwrite
#	include <time.h>
#	include <dirent.h>
#	include <stdlib.h>
#	include <string.h>
#	include <sys/syscall.h>
#	include <fcntl.h>
#	include <stdio.h>
#	define USE_PTRACE
#endif

#if defined(HL_MAC) && defined(__x86_64__)
#	include <mdbg/mdbg.h>
#   define MAC_DEBUG
#endif

#if defined(HL_WIN)
static HANDLE last_process = NULL, last_thread = NULL;
static int last_pid = -1;
static int last_tid = -1;
static HANDLE OpenPID( int pid ) {
	if( pid == last_pid )
		return last_process;
	CloseHandle(last_process);
	last_pid = pid;
	last_process = OpenProcess(PROCESS_ALL_ACCESS, FALSE, pid);
	return last_process;
}
static HANDLE OpenTID( int tid ) {
	if( tid == last_tid )
		return last_thread;
	CloseHandle(last_thread);
	last_tid = tid;
	last_thread = OpenThread(THREAD_ALL_ACCESS, FALSE, tid);
	return last_thread;
}
static void CleanHandles() {
	last_pid = -1;
	last_tid = -1;
	CloseHandle(last_process);
	CloseHandle(last_thread);
	last_process = NULL;
	last_thread = NULL;
}
#endif

#ifdef USE_PTRACE
// The process being debugged, every thread of it traced. A stop of one thread stops the others before it is reported
// (as a debug event stops a whole process on Windows), so the debugger can read any thread's registers and stack, and
// resuming lets them all go on. Threads it starts are traced from their first instruction (PTRACE_O_TRACECLONE).
//
// Its memory is read and written through /proc/<pid>/mem, which a tracer may use (code pages included) whichever of its
// threads is stopped. `child` says whether this process is its parent, which decides who collects its exit status.
typedef struct {
	int tid;
	bool stopped;        // in a ptrace stop collected here
	bool stop_requested; // a SIGSTOP sent to stop it with the others, or of its attach or start, is yet to arrive
	int event;           // what hl_debug_wait is yet to report of its stop, or -1
	int signal;          // a signal for the program, delivered when the thread goes on, or 0
} traced_thread;

static struct {
	int pid;
	int mem;
	bool child;
	traced_thread *threads;
	int count;
	int capacity;
} tracee = { -1, -1, false, NULL, 0, 0 };

static void forget_tracee() {
	if( tracee.mem >= 0 ) close(tracee.mem);
	free(tracee.threads);
	tracee.pid = -1;
	tracee.mem = -1;
	tracee.child = false;
	tracee.threads = NULL;
	tracee.count = tracee.capacity = 0;
}

static traced_thread *find_thread( int tid ) {
	for( int i = 0; i < tracee.count; i++ )
		if( tracee.threads[i].tid == tid ) return &tracee.threads[i];
	return NULL;
}

// A thread just traced: stopped by the SIGSTOP of its attach or start, yet to arrive.
static void add_thread( int tid ) {
	if( tracee.count == tracee.capacity ) {
		tracee.capacity = tracee.capacity == 0 ? 8 : tracee.capacity * 2;
		tracee.threads = (traced_thread*)realloc(tracee.threads, tracee.capacity * sizeof(traced_thread));
	}
	traced_thread *t = &tracee.threads[tracee.count++];
	t->tid = tid;
	t->stopped = false;
	t->stop_requested = true;
	t->event = -1;
	t->signal = 0;
}

static void remove_thread( traced_thread *t ) {
	*t = tracee.threads[--tracee.count];
}

// The parent of `pid`, from its /proc stat (a zombie keeps one): "pid (comm) state ppid ...".
static int parent_of( int pid ) {
	char path[64], buf[512];
	snprintf(path, sizeof(path), "/proc/%d/stat", pid);
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if( fd < 0 ) return -1;
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if( n <= 0 ) return -1;
	buf[n] = 0;
	char *end = strrchr(buf, ')');
	int ppid = -1;
	if( end == NULL || sscanf(end + 1, " %*c %d", &ppid) != 1 ) return -1;
	return ppid;
}

static int process_memory( int pid ) {
	return tracee.pid == pid ? tracee.mem : -1;
}

static long elapsed_ms( struct timespec *since ) {
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return (now.tv_sec - since->tv_sec) * 1000 + (now.tv_nsec - since->tv_nsec) / 1000000;
}

static void sleep_ms() {
	struct timespec pause = { 0, 1000000 };
	nanosleep(&pause, NULL);
}

// Whether the process has ended: the leader's exit, reported once every other thread is gone, is looked at with WNOWAIT
// and collected only by a tracer that is not the parent, which is what lets the parent hear of it; a parent leaves the
// status to its own wait for its child. (A parent's own waits see the stops too: the VS Code adapter, whose Node waits for
// its children, starts its target through a supervisor so that it is not the parent.)
static bool process_ended() {
	siginfo_t info;
	info.si_pid = 0;
	if( waitid(P_PID, tracee.pid, &info, WEXITED | WNOHANG | WNOWAIT) == -1 )
		return errno == ECHILD;
	if( info.si_pid != tracee.pid || (info.si_code != CLD_EXITED && info.si_code != CLD_KILLED && info.si_code != CLD_DUMPED) )
		return false;
	if( !tracee.child ) {
		int status;
		waitpid(tracee.pid, &status, WNOHANG);
	}
	return true;
}

// Collects a stop of `t`: 1 with its waitpid status, 0 when it has none, -1 when the thread is gone. Stops and exits are
// asked for together, as a wait for stops alone fails (ECHILD) on a thread that has exited. A thread's exit is collected;
// the leader's, reported once every other thread is gone, is only looked at and left to process_ended.
static int collect_stop( traced_thread *t, int *status ) {
	bool leader = t->tid == tracee.pid;
	siginfo_t info;
	info.si_pid = 0;
	if( waitid(P_PID, t->tid, &info, WSTOPPED | WEXITED | WNOHANG | __WALL | (leader ? WNOWAIT : 0)) == -1 )
		return errno == EINTR ? 0 : -1;
	if( info.si_pid != t->tid )
		return 0;
	if( info.si_code != CLD_TRAPPED && info.si_code != CLD_STOPPED )
		return leader ? 0 : -1;
	if( leader && waitid(P_PID, t->tid, &info, WSTOPPED | WNOHANG | __WALL) == -1 )
		return errno == EINTR ? 0 : -1;
	// a ptrace stop's si_status is the status waitpid would shift left by 8 (the signal, and an event above it)
	*status = (info.si_status << 8) | 0x7f;
	t->stopped = true;
	return 1;
}

static void rewind_trap( int tid ) {
	struct user_regs_struct regs;
	if( ptrace(PTRACE_GETREGS, tid, 0, &regs) < 0 ) return;
#	ifdef HL_64
	regs.rip--;
#	else
	regs.eip--;
#	endif
	ptrace(PTRACE_SETREGS, tid, 0, &regs);
}

// What a stop of `t` is for the debugger: the hl_debug_wait result to report, or -1 when it is none of its business (its
// own SIGSTOP, a thread starting, a signal for the program), recorded so that `t` goes on correctly. `discard` is for a
// thread stopped while another's stop is reported: a breakpoint it ran into is rewound to run into it again, and a fault
// is left to happen again, rather than kept to report later.
static int stop_event( traced_thread *t, int status, bool discard ) {
	int sig = WSTOPSIG(status);
	if( (status >> 16) == PTRACE_EVENT_CLONE ) {
		unsigned long started = 0;
		if( ptrace(PTRACE_GETEVENTMSG, t->tid, 0, &started) >= 0 && find_thread((int)started) == NULL )
			add_thread((int)started);
		return -1;
	}
	if( sig == SIGSTOP && t->stop_requested ) {
		t->stop_requested = false;
		return -1;
	}
	if( sig == SIGTRAP || sig == SIGSTOP ) {
		if( discard ) {
			siginfo_t info;
			if( sig == SIGTRAP && ptrace(PTRACE_GETSIGINFO, t->tid, 0, &info) >= 0 && info.si_code == SI_KERNEL ) {
				rewind_trap(t->tid);
				return -1;
			}
			t->event = 1;
			return -1;
		}
		return 1;
	}
	if( sig == SIGSEGV ) {
		if( discard ) return -1;
		t->signal = sig;
		return 3;
	}
	t->signal = sig;
	return -1;
}

// Stops every thread but `except`, collecting their stops; a thread started meanwhile is stopped too.
static void stop_others( traced_thread *except ) {
	int except_tid = except == NULL ? -1 : except->tid;
	for( int i = 0; i < tracee.count; i++ ) {
		traced_thread *t = &tracee.threads[i];
		if( t->tid != except_tid && !t->stopped && !t->stop_requested ) {
			syscall(SYS_tgkill, tracee.pid, t->tid, SIGSTOP);
			t->stop_requested = true;
		}
	}
	bool running = true;
	while( running ) {
		running = false;
		for( int i = 0; i < tracee.count; i++ ) {
			traced_thread *t = &tracee.threads[i];
			if( t->tid == except_tid || t->stopped ) continue;
			int status, r = collect_stop(t, &status);
			if( r < 0 ) {
				remove_thread(t);
				i--;
				continue;
			}
			if( r > 0 ) {
				stop_event(t, status, true);
				// a thread it started is yet to stop
				running = true;
				continue;
			}
			if( t->tid == tracee.pid && process_ended() ) return;
			running = true;
		}
		if( running ) sleep_ms();
	}
}

static bool resume_thread( traced_thread *t ) {
	int sig = t->signal;
	t->signal = 0;
	t->stopped = false;
	return ptrace(PTRACE_CONT, t->tid, 0, (void*)(int_val)sig) >= 0;
}

// Traces every thread of `pid` and stops them all; the leader's attach stop is the first event reported. The listing is
// read again until it names no thread not yet traced, as a thread may start one before it is traced itself.
static bool tracee_attach( int pid ) {
	forget_tracee(); // a process ended without a stop, whose pid may now be this one's
	tracee.pid = pid;
	tracee.child = parent_of(pid) == getpid();
	char path[64];
	snprintf(path, sizeof(path), "/proc/%d/task", pid);
	bool more = true;
	while( more ) {
		more = false;
		DIR *tasks = opendir(path);
		if( tasks == NULL ) break;
		struct dirent *entry;
		while( (entry = readdir(tasks)) != NULL ) {
			int tid = atoi(entry->d_name);
			if( tid <= 0 || find_thread(tid) != NULL ) continue;
			if( ptrace(PTRACE_ATTACH, tid, 0, 0) < 0 ) continue; // a thread that has ended
			add_thread(tid);
			more = true;
		}
		closedir(tasks);
		stop_others(NULL);
		for( int i = 0; i < tracee.count; i++ )
			ptrace(PTRACE_SETOPTIONS, tracee.threads[i].tid, 0, (void*)PTRACE_O_TRACECLONE);
	}
	traced_thread *leader = find_thread(pid);
	if( leader == NULL ) {
		for( int i = 0; i < tracee.count; i++ ) ptrace(PTRACE_DETACH, tracee.threads[i].tid, 0, 0);
		forget_tracee();
		return false;
	}
	leader->event = 1;
	snprintf(path, sizeof(path), "/proc/%d/mem", pid);
	tracee.mem = open(path, O_RDWR | O_CLOEXEC);
	return true;
}

static bool tracee_detach( int pid ) {
	if( tracee.pid != pid ) return false;
	stop_others(NULL);
	bool ok = true;
	for( int i = 0; i < tracee.count; i++ ) {
		traced_thread *t = &tracee.threads[i];
		if( ptrace(PTRACE_DETACH, t->tid, 0, (void*)(int_val)t->signal) < 0 ) ok = false;
	}
	forget_tracee();
	return ok;
}

// One look at the process: what hl_debug_wait returns, -1 when nothing happened.
static int tracee_poll( int pid, int *thread ) {
	*thread = pid;
	if( tracee.pid != pid ) return 0;
	for( int i = 0; i < tracee.count; i++ ) {
		traced_thread *t = &tracee.threads[i];
		if( t->event >= 0 ) {
			int event = t->event;
			t->event = -1;
			*thread = t->tid;
			return event;
		}
	}
	if( process_ended() ) return 0;
	for( int i = 0; i < tracee.count; i++ ) {
		traced_thread *t = &tracee.threads[i];
		if( t->stopped ) continue;
		int status, r = collect_stop(t, &status);
		if( r < 0 ) {
			remove_thread(t);
			i--;
			continue;
		}
		if( r == 0 ) continue;
		int event = stop_event(t, status, false);
		if( event < 0 ) {
			resume_thread(t);
			continue;
		}
		int tid = t->tid;
		stop_others(t);
		*thread = tid;
		return event;
	}
	return -1;
}

// Lets only `tid` go on, the other threads held, unless one has a stop to report first.
static bool tracee_resume_alone( int pid, int tid ) {
	if( tracee.pid != pid ) return false;
	for( int i = 0; i < tracee.count; i++ )
		if( tracee.threads[i].event >= 0 ) return true;
	traced_thread *t = find_thread(tid);
	return t != NULL && t->stopped && resume_thread(t);
}

// Lets every thread go on, unless one has a stop to report first, which the next wait reports with the threads still
// stopped.
static bool tracee_resume( int pid ) {
	if( tracee.pid != pid ) return false;
	for( int i = 0; i < tracee.count; i++ )
		if( tracee.threads[i].event >= 0 ) return true;
	bool ok = true;
	for( int i = 0; i < tracee.count; i++ ) {
		traced_thread *t = &tracee.threads[i];
		if( t->stopped && !resume_thread(t) && t->tid == pid ) ok = false;
	}
	return ok;
}
#endif

HL_API bool hl_debug_start( int pid ) {
#	if defined(HL_WIN)
	last_pid = -1;
	return (bool)DebugActiveProcess(pid);
#	elif defined(MAC_DEBUG)
	return mdbg_session_attach(pid);
#	elif defined(USE_PTRACE)
	return tracee_attach(pid);
#	else
	return false;
#	endif
}


HL_API bool hl_debug_stop( int pid ) {
#	if defined(HL_WIN)
	BOOL b = DebugActiveProcessStop(pid);
	CleanHandles();
	return (bool)b;
#	elif defined(MAC_DEBUG)
	return mdbg_session_detach(pid);
#	elif defined(USE_PTRACE)
	return tracee_detach(pid);
#	else
	return false;
#	endif
}

HL_API bool hl_debug_breakpoint( int pid ) {
#	if defined(HL_WIN)
	return (bool)DebugBreakProcess(OpenPID(pid));
#	elif defined(MAC_DEBUG)
	return mdbg_session_pause(pid);
#	elif defined(USE_PTRACE)
	return kill(pid,SIGTRAP) == 0;
#	else
	return false;
#	endif
}

HL_API bool hl_debug_read( int pid, vbyte *addr, vbyte *buffer, int size ) {
#	if defined(HL_WIN)
	return (bool)ReadProcessMemory(OpenPID(pid),addr,buffer,size,NULL);
#	elif defined(MAC_DEBUG)
	return mdbg_read_memory(pid, addr, buffer, size);
#	elif defined(USE_PTRACE)
	int fd = process_memory(pid);
	while( fd >= 0 && size > 0 ) {
		ssize_t n = pread(fd, buffer, size, (off_t)(int_val)addr);
		if( n <= 0 ) return false;
		addr += n;
		buffer += n;
		size -= (int)n;
	}
	return fd >= 0;
#	else
	return false;
#	endif
}

HL_API bool hl_debug_write( int pid, vbyte *addr, vbyte *buffer, int size ) {
#	if defined(HL_WIN)
	return (bool)WriteProcessMemory(OpenPID(pid),addr,buffer,size,NULL);
#	elif defined(MAC_DEBUG)
	return mdbg_write_memory(pid, addr, buffer, size);
#	elif defined(USE_PTRACE)
	int fd = process_memory(pid);
	while( fd >= 0 && size > 0 ) {
		ssize_t n = pwrite(fd, buffer, size, (off_t)(int_val)addr);
		if( n <= 0 ) return false;
		addr += n;
		buffer += n;
		size -= (int)n;
	}
	return fd >= 0;
#	else
	return false;
#	endif
}

HL_API bool hl_debug_flush( int pid, vbyte *addr, int size ) {
#	if defined(HL_WIN)
	return (bool)FlushInstructionCache(OpenPID(pid),addr,size);
#	elif defined(MAC_DEBUG)
	return true;
#	elif defined(USE_PTRACE)
	return true;
#	else
	return false;
#	endif
}

#ifdef MAC_DEBUG
static int get_reg( int r ) {
	switch( r ) {
		case 0: return REG_RSP;
		case 1: return REG_RBP;
		case 2: return REG_RIP;
		case 3: return REG_RFLAGS;
		case 4: return REG_DR0;
		case 5: return REG_DR1;
		case 6: return REG_DR2;
		case 7: return REG_DR3;
		case 8: return REG_DR6;
		case 9: return REG_DR7;
		case 10: return REG_RAX;
	}
	return -1;
}
#endif

#ifdef USE_PTRACE
// Where register `r` is in the tracee: an offset into its `struct user`, or for an xmm register -offset-1 into its saved
// FP state. Whether there is such a register is returned apart, since r15 starts `user_regs_struct` at offset 0.
static bool get_reg( int r, void **location ) {
		struct user_regs_struct *regs = NULL;
		struct user *user = NULL;
		struct user_fpregs_struct *fp = NULL;
		if( r >= 11 && (r & 1) != 0 ) {
			int index = (r - 11) >> 1;
			if( index < 0 || index >= 16 ) return false;
			*location = (void*)(-((int_val)&fp->xmm_space[index * 4])-1);
			return true;
		}
		switch( r ) {
		case -1: *location = &user->u_fpstate; return true;
#		ifdef HL_64
		case 0: *location = &regs->rsp; return true;
		case 1: *location = &regs->rbp; return true;
		case 2: *location = &regs->rip; return true;
		case 10: *location = &regs->rax; return true;
		case 12: *location = &regs->rcx; return true;
		case 14: *location = &regs->rdx; return true;
		case 16: *location = &regs->rbx; return true;
		case 18: *location = &regs->rsp; return true;
		case 20: *location = &regs->rbp; return true;
		case 22: *location = &regs->rsi; return true;
		case 24: *location = &regs->rdi; return true;
		case 26: *location = &regs->r8; return true;
		case 28: *location = &regs->r9; return true;
		case 30: *location = &regs->r10; return true;
		case 32: *location = &regs->r11; return true;
		case 34: *location = &regs->r12; return true;
		case 36: *location = &regs->r13; return true;
		case 38: *location = &regs->r14; return true;
		case 40: *location = &regs->r15; return true;
#		else
		case 0: *location = &regs->esp; return true;
		case 1: *location = &regs->ebp; return true;
		case 2: *location = &regs->eip; return true;
		case 10: *location = &regs->eax; return true;
		case 12: *location = &regs->ecx; return true;
		case 14: *location = &regs->edx; return true;
		case 16: *location = &regs->ebx; return true;
		case 18: *location = &regs->esp; return true;
		case 20: *location = &regs->ebp; return true;
		case 22: *location = &regs->esi; return true;
		case 24: *location = &regs->edi; return true;
#		endif
		case 3: *location = &regs->eflags; return true;
		case 4: *location = &user->u_debugreg[0]; return true;
		case 5: *location = &user->u_debugreg[1]; return true;
		case 6: *location = &user->u_debugreg[2]; return true;
		case 7: *location = &user->u_debugreg[3]; return true;
		case 8: *location = &user->u_debugreg[6]; return true;
		case 9: *location = &user->u_debugreg[7]; return true;
		default: return false;
		}
}
#endif

HL_API int hl_debug_wait( int pid, int *thread, int timeout ) {
#	if defined(HL_WIN)
	DEBUG_EVENT e;
	if( !WaitForDebugEvent(&e,timeout) )
		return -1;
	*thread = e.dwThreadId;
	switch( e.dwDebugEventCode ) {
	case EXCEPTION_DEBUG_EVENT:
		switch( e.u.Exception.ExceptionRecord.ExceptionCode ) {
		case EXCEPTION_BREAKPOINT:
		case 0x4000001F: // STATUS_WX86_BREAKPOINT
			return 1;
		case EXCEPTION_SINGLE_STEP:
		case 0x4000001E: // STATUS_WX86_SINGLE_STEP
			return 2;
		case 0x406D1388: // MS_VC_EXCEPTION (see SetThreadName)
			ContinueDebugEvent(e.dwProcessId, e.dwThreadId, DBG_CONTINUE);
			break;
		case 0xE06D7363: // C++ EH EXCEPTION
		case 0x6BA: // File Dialog EXCEPTION
			ContinueDebugEvent(e.dwProcessId, e.dwThreadId, DBG_EXCEPTION_NOT_HANDLED);
			break;
		case EXCEPTION_STACK_OVERFLOW:
			return 5;
		default:
			return 3;
		}
		break;
	case EXIT_PROCESS_DEBUG_EVENT:
		return 0;
	default:
		ContinueDebugEvent(e.dwProcessId, e.dwThreadId, DBG_CONTINUE);
		break;
	}
	return 4;
#	elif defined(MAC_DEBUG)
	return mdbg_session_wait(pid, thread, timeout);
#	elif defined(USE_PTRACE)
	// ptrace reports only through waitpid, which takes no timeout, and waiting on SIGCHLD would contend with the host's own
	// child handling (Node's): the tracee is looked at every millisecond until the timeout.
	struct timespec since;
	clock_gettime(CLOCK_MONOTONIC, &since);
	while( true ) {
		int r = tracee_poll(pid, thread);
		if( r != -1 || elapsed_ms(&since) >= timeout )
			return r;
		sleep_ms();
	}
#	else
	return 0;
#	endif
}

HL_API bool hl_debug_resume( int pid, int thread ) {
#	if defined(HL_WIN)
	return (bool)ContinueDebugEvent(pid, thread, DBG_CONTINUE);
#	elif defined(MAC_DEBUG)
	return mdbg_session_resume(pid);
#	elif defined(USE_PTRACE)
	return tracee_resume(pid);
#	else
	return false;
#	endif
}

// Resumes only `thread`, the others held: for one instruction past a breakpoint whose original byte is back, which no
// other thread may run through meanwhile. Elsewhere than Linux the other threads are not held yet, and go on too.
HL_API bool hl_debug_resume_alone( int pid, int thread ) {
#	if defined(USE_PTRACE)
	return tracee_resume_alone(pid, thread);
#	else
	return hl_debug_resume(pid, thread);
#	endif
}

#ifdef HL_WIN
DWORD64 *GetContextReg( CONTEXT *c, int reg ) {
	switch( reg ) {
	case 0: return &c->Rsp;
	case 1: return &c->Rbp;
	case 2: return &c->Rip;
	case 4: return &c->Dr0;
	case 5: return &c->Dr1;
	case 6: return &c->Dr2;
	case 7: return &c->Dr3;
	case 8: return &c->Dr6;
	case 9: return &c->Dr7;
	default:
		if( reg & 1 )
			return &c->FltSave.XmmRegisters[(reg-10)>>1].Low;
		return &c->Rax + ((reg - 10) >> 1);
	}
}
#endif

HL_API void *hl_debug_read_register( int pid, int thread, int reg, bool is64 ) {
#	if defined(HL_WIN)
#	ifndef HL_64
	return NULL;
#	else
	if( !is64 ) return NULL;
	CONTEXT c;
	c.ContextFlags = CONTEXT_FULL | CONTEXT_DEBUG_REGISTERS;
	if( !GetThreadContext(OpenTID(thread),&c) )
		return NULL;
	if( reg == 3 )
		return (void*)(int_val)c.EFlags;
	return (void*)*GetContextReg(&c,reg);
#endif
#	elif defined(MAC_DEBUG)
	return mdbg_read_register(pid, thread, get_reg(reg), is64);
#	elif defined(USE_PTRACE)
	void *r, *fpstate;
	if( !get_reg(reg, &r) ) return NULL;
	if( ((int_val)r) < 0 ) {
		// peek FP ptr
		get_reg(-1, &fpstate);
		char *addr = (char*)ptrace(PTRACE_PEEKUSER,thread,fpstate,0);
		void *out = NULL;
		hl_debug_read(pid, addr + (-((int_val)r)-1), (vbyte*)&out, sizeof(void*));
		return out;
	}
	return (void*)ptrace(PTRACE_PEEKUSER,thread,r,0);
#	else
	return NULL;
#	endif
}

HL_API bool hl_debug_write_register( int pid, int thread, int reg, void *value, bool is64 ) {
#	if defined(HL_WIN)
#	ifndef HL_64
	return NULL;
#	else
	CONTEXT c;
	c.ContextFlags = CONTEXT_FULL | CONTEXT_DEBUG_REGISTERS;
	if( !GetThreadContext(OpenTID(thread),&c) )
		return false;
	if( reg == 3 )
		c.EFlags = (int)(int_val)value;
	else
		*GetContextReg(&c,reg) = (DWORD64)value;
	return (bool)SetThreadContext(OpenTID(thread),&c);
#	endif
#	elif defined(MAC_DEBUG)
	return mdbg_write_register(pid, thread, get_reg(reg), value, is64);
#	elif defined(USE_PTRACE)
	void *r;
	return get_reg(reg, &r) && ((int_val)r) >= 0 && ptrace(PTRACE_POKEUSER,thread,r,value) >= 0;
#	else
	return false;
#	endif
}

DEFINE_PRIM(_BOOL, debug_start, _I32);
DEFINE_PRIM(_VOID, debug_stop, _I32);
DEFINE_PRIM(_BOOL, debug_breakpoint, _I32);
DEFINE_PRIM(_BOOL, debug_read, _I32 _BYTES _BYTES _I32);
DEFINE_PRIM(_BOOL, debug_write, _I32 _BYTES _BYTES _I32);
DEFINE_PRIM(_BOOL, debug_flush, _I32 _BYTES _I32);
DEFINE_PRIM(_I32, debug_wait, _I32 _REF(_I32) _I32);
DEFINE_PRIM(_BOOL, debug_resume, _I32 _I32);
DEFINE_PRIM(_BOOL, debug_resume_alone, _I32 _I32);
DEFINE_PRIM(_BYTES, debug_read_register, _I32 _I32 _I32 _BOOL);
DEFINE_PRIM(_BOOL, debug_write_register, _I32 _I32 _I32 _BYTES _BOOL);
