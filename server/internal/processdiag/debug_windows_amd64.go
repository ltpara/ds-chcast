package processdiag

import (
	"context"
	"crypto/rand"
	"crypto/sha256"
	"encoding/binary"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"sync"
	"time"
	"unsafe"

	"golang.org/x/sys/windows"
)

var (
	kernel32                  = windows.NewLazySystemDLL("kernel32.dll")
	debugActiveProcess        = kernel32.NewProc("DebugActiveProcess")
	debugActiveProcessStop    = kernel32.NewProc("DebugActiveProcessStop")
	debugSetProcessKillOnExit = kernel32.NewProc("DebugSetProcessKillOnExit")
	waitForDebugEvent         = kernel32.NewProc("WaitForDebugEvent")
	continueDebugEvent        = kernel32.NewProc("ContinueDebugEvent")
	getThreadContext          = kernel32.NewProc("GetThreadContext")
	miniDumpWriteDump         = windows.NewLazySystemDLL("dbghelp.dll").NewProc("MiniDumpWriteDump")
	dumpMutex                 sync.Mutex // DbgHelp calls are documented as single threaded.
	ntdll                     = windows.NewLazySystemDLL("ntdll.dll")
	attachBreakIn             = ntdll.NewProc("DbgUiRemoteBreakin")
	attachBreakPoint          = ntdll.NewProc("DbgBreakPoint")
	dbgUiConnectToDbg         = ntdll.NewProc("DbgUiConnectToDbg")
	// testHookAttached runs immediately after DebugActiveProcess succeeds.
	// Tests use it to end the observer process at the earliest attached point.
	testHookAttached func()
)

const (
	exceptionDebugEvent     = 1
	createThreadDebugEvent  = 2
	createProcessDebugEvent = 3
	exitThreadDebugEvent    = 4
	exitProcessDebugEvent   = 5
	loadDLLDebugEvent       = 6
	unloadDLLDebugEvent     = 7
	dbgContinue             = 0x00010002
	dbgExceptionNotHandled  = 0x80010001
	exceptionBreakpoint     = 0x80000003
	// Debugger notifications raised as exceptions. The MSVC SetThreadName
	// convention reaches WaitForDebugEvent as a first-chance exception (16
	// of 28 first-chance records in the 2026-12-05 Flutter run). The two
	// debug-string codes are normally converted to OUTPUT_DEBUG_STRING_EVENT
	// and are filtered in case a Windows version delivers them raw.
	dbgPrintExceptionC     = 0x40010006
	dbgPrintExceptionWideC = 0x4001000A
	msvcSetThreadName      = 0x406D1388
	maxFirstChanceRecords  = 128
	imageFileMachineAMD64  = 0x8664
)

// retryPolicy bounds how long a save waits for a reader (an editor, indexer
// or antivirus scanner) that opened debugger.json without FILE_SHARE_DELETE.
type retryPolicy struct {
	attempts        int
	delay, maxDelay time.Duration
}

var (
	// Checkpoints run while the target is stopped at a debug event, so they
	// give up after about 0.2 seconds and observation continues.
	checkpointRetry = retryPolicy{attempts: 8, delay: 2 * time.Millisecond, maxDelay: 64 * time.Millisecond}
	// The final save runs after the target has exited or been released.
	finalRetry = retryPolicy{attempts: 20, delay: 10 * time.Millisecond, maxDelay: 250 * time.Millisecond}
)

// Windows x64 ABI: the largest DEBUG_EVENT union member is the 160-byte
// EXCEPTION_DEBUG_INFO; the union starts at offset 16, not offset 12.
type debugEvent struct {
	Code, PID, TID uint32
	Padding        uint32
	Data           [160]byte
}

type exceptionRecord struct {
	Code, Flags               uint32
	Record, Address           uintptr
	NumberParameters, Padding uint32
	Information               [15]uintptr
}

type exceptionDebugInfo struct {
	Record      exceptionRecord
	FirstChance uint32
}

// DbgHelp applies pack(4), even on x64: ThreadId is at 0, the unaligned
// 64-bit ExceptionPointers at 4, and ClientPointers at 12. Go structs cannot
// express that packing, so encode the 16-byte argument explicitly.
type miniDumpExceptionInformation [16]byte

type exceptionPointers struct {
	Record  *exceptionRecord
	Context unsafe.Pointer
}

type observer struct {
	session           *Session
	process           windows.Handle
	report            Report
	modules           map[uintptr]string
	threadStarts      map[uint32]uintptr
	firstChanceCount  int
	ready             chan error
	readySent         bool
	initialBreakpoint bool
	exited            bool
	dumpErrors        error
	resumeThread      windows.Handle
	// startedSuspended and initialThread identify the loader's start-up
	// breakpoint, which exists only because the debugger attached first.
	startedSuspended bool
	initialThread    uint32
}

// Attach watches only the given PID. It returns after the debugger's initial
// attach breakpoint is continued, so fixture faults can be released safely.
func Attach(ctx context.Context, pid uint32, options Options) (*Session, error) {
	if pid == 0 || options.OutputDir == "" {
		return nil, errors.New("diagnostic PID and output directory are required")
	}
	access := uint32(windows.PROCESS_QUERY_INFORMATION | windows.PROCESS_VM_READ)
	process, err := windows.OpenProcess(access, false, pid)
	if err != nil {
		return nil, fmt.Errorf("open diagnostic target %d: %w", pid, err)
	}
	// The event decoding, CONTEXT and dump code are x64-only. Refuse before
	// creating evidence or attaching rather than misreading a 32-bit target.
	if err := checkTargetMachine(process); err != nil {
		windows.CloseHandle(process)
		return nil, fmt.Errorf("diagnostic target %d: %w", pid, err)
	}
	var resumeThread windows.Handle
	if options.ResumeSuspendedTarget {
		resumeThread, err = initialThread(pid)
		if err != nil {
			windows.CloseHandle(process)
			return nil, err
		}
	}
	closeHandles := func() {
		windows.CloseHandle(process)
		if resumeThread != 0 {
			windows.CloseHandle(resumeThread)
		}
	}
	image := make([]uint16, 32768)
	size := uint32(len(image))
	if err := windows.QueryFullProcessImageName(process, 0, &image[0], &size); err != nil {
		closeHandles()
		return nil, fmt.Errorf("query diagnostic target image: %w", err)
	}
	imagePath := windows.UTF16ToString(image[:size])
	file, err := os.Open(imagePath)
	if err != nil {
		closeHandles()
		return nil, fmt.Errorf("open diagnostic target image: %w", err)
	}
	digest := sha256.New()
	_, hashErr := io.Copy(digest, file)
	file.Close()
	var created, exit, kernel, user windows.Filetime
	timesErr := windows.GetProcessTimes(process, &created, &exit, &kernel, &user)
	if err := errors.Join(hashErr, timesErr); err != nil {
		closeHandles()
		return nil, fmt.Errorf("read diagnostic target identity: %w", err)
	}
	directory, err := privateDirectory(options.OutputDir)
	if err != nil {
		closeHandles()
		return nil, err
	}
	watchCtx, cancel := context.WithCancel(ctx)
	session := &Session{Directory: directory, Path: filepath.Join(directory, "debugger.json"),
		cancel: cancel, done: make(chan struct{})}
	watcher := &observer{session: session, process: process, modules: make(map[uintptr]string), threadStarts: make(map[uint32]uintptr),
		ready: make(chan error, 1), resumeThread: resumeThread, startedSuspended: options.ResumeSuspendedTarget, report: Report{
			Version: 1, PID: pid, Executable: filepath.Base(imagePath), ExecutableSHA256: fmt.Sprintf("%x", digest.Sum(nil)),
			ProcessCreatedAt: time.Unix(0, created.Nanoseconds()).UTC(), AttachedAt: time.Now().UTC(),
			State: "attaching", CaptureDump: options.CaptureDump, Exceptions: []Exception{},
		}}
	go watcher.run(watchCtx)
	if err := <-watcher.ready; err != nil {
		cancel()
		<-session.done
		return nil, err
	}
	return session, nil
}

// checkTargetMachine refuses WOW64 (32-bit) targets. IsWow64Process2 exists
// from Windows 10 1709; older systems fall back to IsWow64Process.
func checkTargetMachine(process windows.Handle) error {
	var processMachine, nativeMachine uint16
	err := windows.IsWow64Process2(process, &processMachine, &nativeMachine)
	var missing *windows.DLLError
	if errors.As(err, &missing) {
		var wow64 bool
		if err := windows.IsWow64Process(process, &wow64); err != nil {
			return fmt.Errorf("query target architecture: %w", err)
		}
		if wow64 {
			return fmt.Errorf("%w: the target is a 32-bit WOW64 process", ErrUnsupported)
		}
		return nil
	}
	if err != nil {
		return fmt.Errorf("query target architecture: %w", err)
	}
	// IMAGE_FILE_MACHINE_UNKNOWN means the target is not running under WOW64.
	if processMachine != 0 {
		return fmt.Errorf("%w: the target is a 32-bit WOW64 process (machine 0x%04X)", ErrUnsupported, processMachine)
	}
	return nil
}

// initialThread opens the only thread of a process created suspended. Its
// handle is opened before attaching, when no debugger thread exists yet.
func initialThread(pid uint32) (windows.Handle, error) {
	snapshot, err := windows.CreateToolhelp32Snapshot(windows.TH32CS_SNAPTHREAD, 0)
	if err != nil {
		return 0, fmt.Errorf("list diagnostic target threads: %w", err)
	}
	defer windows.CloseHandle(snapshot)
	entry := windows.ThreadEntry32{Size: uint32(unsafe.Sizeof(windows.ThreadEntry32{}))}
	var threads []uint32
	for err = windows.Thread32First(snapshot, &entry); err == nil; err = windows.Thread32Next(snapshot, &entry) {
		if entry.OwnerProcessID == pid {
			threads = append(threads, entry.ThreadID)
		}
	}
	if !errors.Is(err, windows.ERROR_NO_MORE_FILES) {
		return 0, fmt.Errorf("list diagnostic target threads: %w", err)
	}
	if len(threads) != 1 {
		return 0, fmt.Errorf("a suspended diagnostic target must have exactly one thread; PID %d has %d", pid, len(threads))
	}
	thread, err := windows.OpenThread(windows.THREAD_SUSPEND_RESUME, false, threads[0])
	if err != nil {
		return 0, fmt.Errorf("open diagnostic target thread: %w", err)
	}
	return thread, nil
}

// prepareDebugObject closes the kill-on-exit window. DebugActiveProcess
// creates the calling thread's debug object with DEBUG_KILL_ON_CLOSE when the
// thread has none. Creating the object first and clearing that flag before
// attaching means there is no instant in which this observer exiting would
// terminate the target. DebugActiveProcess reuses the existing object.
func prepareDebugObject() error {
	if err := dbgUiConnectToDbg.Find(); err != nil {
		return fmt.Errorf("create debug object: %w", err)
	}
	if status, _, _ := dbgUiConnectToDbg.Call(); int32(status) < 0 {
		return fmt.Errorf("create debug object: NTSTATUS 0x%08X", uint32(status))
	}
	if _, err := boolCall(debugSetProcessKillOnExit, 0); err != nil {
		return fmt.Errorf("disable debugger kill on exit: %w", err)
	}
	return nil
}

func privateDirectory(root string) (string, error) {
	if err := os.MkdirAll(root, 0700); err != nil {
		return "", err
	}
	user, err := windows.GetCurrentProcessToken().GetTokenUser()
	if err != nil {
		return "", err
	}
	// Create the private directory with its protected ACL from the outset;
	// no dump is ever written with a permissive inherited directory ACL.
	descriptor, err := windows.SecurityDescriptorFromString(
		"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;" + user.User.Sid.String() + ")")
	if err != nil {
		return "", err
	}
	attributes := windows.SecurityAttributes{SecurityDescriptor: descriptor}
	attributes.Length = uint32(unsafe.Sizeof(attributes))
	var nonce [16]byte
	if _, err := rand.Read(nonce[:]); err != nil {
		return "", err
	}
	directory, err := filepath.Abs(filepath.Join(root, fmt.Sprintf("process-diagnostics-%x", nonce[:])))
	if err != nil {
		return "", err
	}
	encoded, err := windows.UTF16PtrFromString(directory)
	if err != nil {
		return "", err
	}
	if err := windows.CreateDirectory(encoded, &attributes); err != nil {
		return "", fmt.Errorf("create protected diagnostics directory: %w", err)
	}
	return directory, nil
}

func (o *observer) announce(err error) {
	if !o.readySent {
		o.readySent = true
		o.ready <- err
	}
}

func (o *observer) run(ctx context.Context) {
	runtime.LockOSThread()
	defer runtime.UnlockOSThread()
	defer close(o.session.done)
	defer windows.CloseHandle(o.process)
	defer func() {
		if o.resumeThread != 0 {
			windows.CloseHandle(o.resumeThread)
		}
	}()
	attached := false
	defer func() {
		if attached && !o.exited {
			_, err := boolCall(debugActiveProcessStop, uintptr(o.report.PID))
			o.session.err = errors.Join(o.session.err, err)
		}
		o.session.err = errors.Join(o.session.err, o.dumpErrors)
		if !o.readySent {
			err := o.session.err
			if err == nil {
				err = errors.New("target exited before debugger became ready")
			}
			o.announce(err)
		}
		now := time.Now().UTC()
		o.report.EndedAt = &now
		if o.session.err != nil {
			o.report.State = "observer_failed"
			o.report.Error = o.session.err.Error()
		}
		// The final evidence is always attempted, with a longer retry budget
		// than checkpoints; only its failure fails a completed session.
		if err := o.save(finalRetry); err != nil {
			o.session.err = errors.Join(o.session.err, fmt.Errorf("save final diagnostics: %w", err))
		}
	}()
	// The first save proves the protected directory is writable before the
	// target is touched, so this one remains fatal.
	if err := o.save(checkpointRetry); err != nil {
		o.session.err = err
		return
	}
	if err := prepareDebugObject(); err != nil {
		o.session.err = err
		return
	}
	if _, err := boolCall(debugActiveProcess, uintptr(o.report.PID)); err != nil {
		o.session.err = fmt.Errorf("attach debugger: %w", err)
		return
	}
	attached = true
	if testHookAttached != nil {
		testHookAttached()
	}
	if o.resumeThread != 0 {
		// The debug port is attached, so every exception from the first
		// instruction onward is reported. Debug-event suspensions and the
		// CREATE_SUSPENDED count are independent; this removes only the latter.
		if _, err := windows.ResumeThread(o.resumeThread); err != nil {
			o.session.err = fmt.Errorf("resume suspended diagnostic target: %w", err)
			return
		}
		windows.CloseHandle(o.resumeThread)
		o.resumeThread = 0
	}
	for {
		if ctx.Err() != nil {
			o.report.State = "detached"
			if !o.readySent {
				o.session.err = ctx.Err()
			}
			return
		}
		if !o.readySent && time.Since(o.report.AttachedAt) > 10*time.Second {
			o.session.err = errors.New("initial debugger breakpoint timed out")
			return
		}
		var event debugEvent
		if _, err := boolCall(waitForDebugEvent, uintptr(unsafe.Pointer(&event)), 250); err != nil {
			if errors.Is(err, windows.ERROR_SEM_TIMEOUT) {
				continue
			}
			o.session.err = fmt.Errorf("wait for debug event: %w", err)
			return
		}
		// Never attribute a child event to the viewer. If Windows delivers
		// an inherited debug event, immediately release that child from the
		// debugger after continuing its event; only the requested PID stays.
		if event.PID != o.report.PID {
			releaseEventHandles(&event)
			status := uint32(dbgContinue)
			if event.Code == exceptionDebugEvent {
				status = dbgExceptionNotHandled
			}
			_, continueErr := boolCall(continueDebugEvent, uintptr(event.PID), uintptr(event.TID), uintptr(status))
			if event.Code != exitProcessDebugEvent {
				_, detachErr := boolCall(debugActiveProcessStop, uintptr(event.PID))
				continueErr = errors.Join(continueErr, detachErr)
			}
			if continueErr != nil {
				o.session.err = continueErr
				return
			}
			continue
		}
		status, ready := o.event(&event)
		if _, err := boolCall(continueDebugEvent, uintptr(event.PID), uintptr(event.TID), uintptr(status)); err != nil {
			o.session.err = err
			return
		}
		if ready {
			o.report.State = "attached"
			o.checkpoint()
			o.announce(nil)
		}
		if o.exited {
			return
		}
	}
}

func releaseEventHandles(event *debugEvent) {
	data := unsafe.Pointer(&event.Data[0])
	switch event.Code {
	case createProcessDebugEvent, loadDLLDebugEvent:
		if handle := *(*windows.Handle)(data); handle != 0 {
			windows.CloseHandle(handle)
		}
	}
}

func (o *observer) event(event *debugEvent) (uint32, bool) {
	data := unsafe.Pointer(&event.Data[0])
	switch event.Code {
	case createProcessDebugEvent:
		o.initialThread = event.TID
		// CREATE_PROCESS_DEBUG_INFO starts with hFile, hProcess, hThread,
		// lpBaseOfImage. Only hFile is explicitly closed. Windows closes the
		// debug hProcess/hThread after their exit event is continued; closing
		// them early lets that later close corrupt reused debugger handles.
		fields := (*[4]uintptr)(data)
		o.modules[fields[3]] = moduleName(windows.Handle(fields[0]))
		o.threadStarts[event.TID] = *(*uintptr)(unsafe.Add(data, 48))
		if fields[0] != 0 {
			windows.CloseHandle(windows.Handle(fields[0]))
		}
	case createThreadDebugEvent:
		// hThread is closed by Windows after EXIT_THREAD_DEBUG_EVENT.
		o.threadStarts[event.TID] = *(*uintptr)(unsafe.Add(data, 16))
	case exitThreadDebugEvent:
		delete(o.threadStarts, event.TID)
	case loadDLLDebugEvent:
		fields := (*[2]uintptr)(data)
		o.modules[fields[1]] = moduleName(windows.Handle(fields[0]))
		if fields[0] != 0 {
			windows.CloseHandle(windows.Handle(fields[0]))
		}
	case unloadDLLDebugEvent:
		delete(o.modules, *(*uintptr)(data))
	case exceptionDebugEvent:
		info := (*exceptionDebugInfo)(data)
		if !o.initialBreakpoint && info.FirstChance != 0 && info.Record.Code == exceptionBreakpoint &&
			o.isAttachBreakpoint(event.TID, info.Record.Address) {
			o.initialBreakpoint = true
			return dbgContinue, true
		}
		if o.isLoaderBreakpoint(event.TID, info) {
			// The target's loader breaks once during process initialization
			// when a debugger is already attached (WinDbg's "ibp"), inside a
			// handler that resumes start-up. Pass it through as before, but do
			// not report this debugger artifact as an application breakpoint.
			o.report.LoaderBreakpoint = true
			return dbgExceptionNotHandled, false
		}
		if status, suppressed := debugNotification(info.Record.Code, info.FirstChance != 0); suppressed {
			o.report.SuppressedNotifications++
			return status, false
		}
		evidence := Exception{Time: time.Now().UTC(), ThreadID: event.TID,
			Code: fmt.Sprintf("0x%08X", info.Record.Code), Address: fmt.Sprintf("0x%016X", info.Record.Address),
			FirstChance: info.FirstChance != 0}
		var memory windows.MemoryBasicInformation
		if err := windows.VirtualQueryEx(o.process, info.Record.Address, &memory, unsafe.Sizeof(memory)); err == nil {
			if name := o.modules[memory.AllocationBase]; name != "" {
				evidence.Module = name
				evidence.ModuleOffset = fmt.Sprintf("0x%X", info.Record.Address-memory.AllocationBase)
			}
		}
		if evidence.FirstChance {
			o.firstChanceCount++
			if o.firstChanceCount > maxFirstChanceRecords {
				o.report.DroppedFirstChance++
				return dbgExceptionNotHandled, false
			}
		} else if o.report.CaptureDump {
			evidence.Dump = fmt.Sprintf("exception-%06d.dmp", len(o.report.Exceptions)+1)
			if err := writeDump(o.process, o.report.PID, event.TID, info.Record,
				filepath.Join(o.session.Directory, evidence.Dump)); err != nil {
				evidence.Dump = ""
				evidence.DumpError = err.Error()
				o.dumpErrors = errors.Join(o.dumpErrors, err)
			}
		}
		o.report.Exceptions = append(o.report.Exceptions, evidence)
		o.checkpoint()
		return dbgExceptionNotHandled, false
	case exitProcessDebugEvent:
		code := *(*uint32)(data)
		o.report.ExitCode = &code
		o.report.ExitCodeHex = fmt.Sprintf("0x%08X", code)
		o.report.State = "exited"
		o.exited = true
	}
	return dbgContinue, false
}

// debugNotification identifies first-chance exceptions that are debugger
// notifications rather than faults, so they neither consume the first-chance
// record budget nor force an fsync'd rewrite per event. Switching to
// WaitForDebugEventEx would change only how the Unicode debug string is
// reported; thread naming would still arrive here, so the codes are filtered
// instead and the observer keeps the API available on every Windows version.
// A second-chance occurrence is a real unhandled exception and is recorded.
func debugNotification(code uint32, firstChance bool) (uint32, bool) {
	if !firstChance {
		return 0, false
	}
	switch code {
	case dbgPrintExceptionC, dbgPrintExceptionWideC:
		// DBG_CONTINUE tells OutputDebugString the debugger consumed it.
		return dbgContinue, true
	case msvcSetThreadName:
		// The raiser handles this itself; pass it through as without a
		// debugger.
		return dbgExceptionNotHandled, true
	}
	return 0, false
}

func (o *observer) isLoaderBreakpoint(tid uint32, info *exceptionDebugInfo) bool {
	if !o.startedSuspended || o.report.LoaderBreakpoint || info.FirstChance == 0 ||
		info.Record.Code != exceptionBreakpoint || tid != o.initialThread {
		return false
	}
	var memory windows.MemoryBasicInformation
	if err := windows.VirtualQueryEx(o.process, info.Record.Address, &memory, unsafe.Sizeof(memory)); err != nil {
		return false
	}
	return strings.EqualFold(o.modules[memory.AllocationBase], "ntdll.dll")
}

func (o *observer) isAttachBreakpoint(tid uint32, address uintptr) bool {
	// Identify the debugger-created break-in thread and DbgBreakPoint by
	// their offsets inside the target's ntdll. A real application breakpoint
	// arriving before the attach breakpoint must still reach its SEH handler.
	if err := attachBreakIn.Find(); err != nil {
		return false
	}
	if err := attachBreakPoint.Find(); err != nil {
		return false
	}
	localBase := uintptr(ntdll.Handle())
	startOffset := attachBreakIn.Addr() - localBase
	breakOffset := attachBreakPoint.Addr() - localBase
	for targetBase, name := range o.modules {
		if !strings.EqualFold(name, "ntdll.dll") {
			continue
		}
		if o.threadStarts[tid] == targetBase+startOffset &&
			(address == targetBase+breakOffset || address == targetBase+breakOffset+1) {
			return true
		}
	}
	return false
}

//go:uintptrescapes
func boolCall(proc *windows.LazyProc, args ...uintptr) (uintptr, error) {
	result, _, err := proc.Call(args...)
	if result == 0 {
		if err == windows.ERROR_SUCCESS {
			err = errors.New(proc.Name + " returned false")
		}
		return result, err
	}
	return result, nil
}

func moduleName(handle windows.Handle) string {
	if handle == 0 {
		return ""
	}
	buffer := make([]uint16, 32768)
	size, err := windows.GetFinalPathNameByHandle(handle, &buffer[0], uint32(len(buffer)), 0)
	if err != nil || size >= uint32(len(buffer)) {
		return ""
	}
	return filepath.Base(windows.UTF16ToString(buffer[:size]))
}

// checkpoint saves intermediate evidence. A failure, such as a reader holding
// debugger.json open for longer than the retry budget, is recorded and does
// not stop observation: the next save, and at the latest the final save,
// writes the complete evidence including the failure count.
func (o *observer) checkpoint() {
	if err := o.save(checkpointRetry); err != nil {
		o.report.SaveFailures++
		o.report.LastSaveError = err.Error()
	}
}

func (o *observer) save(policy retryPolicy) error {
	data, err := json.MarshalIndent(o.report, "", "  ")
	if err != nil {
		return err
	}
	file, err := os.CreateTemp(o.session.Directory, ".debugger-*.tmp")
	if err != nil {
		return err
	}
	temporary := file.Name()
	defer os.Remove(temporary)
	_, writeErr := file.Write(append(data, '\n'))
	syncErr := file.Sync()
	closeErr := file.Close()
	if err := errors.Join(writeErr, syncErr, closeErr); err != nil {
		return err
	}
	return renameWithRetry(temporary, o.session.Path, policy)
}

// renameWithRetry replaces target. MoveFileEx fails with a sharing or access
// error while another process has the target open without FILE_SHARE_DELETE.
func renameWithRetry(source, target string, policy retryPolicy) error {
	delay := policy.delay
	for attempt := 1; ; attempt++ {
		err := os.Rename(source, target)
		if err == nil || attempt >= policy.attempts || !transientFileError(err) {
			return err
		}
		time.Sleep(delay)
		delay = min(2*delay, policy.maxDelay)
	}
}

func transientFileError(err error) bool {
	return errors.Is(err, windows.ERROR_SHARING_VIOLATION) || errors.Is(err, windows.ERROR_ACCESS_DENIED) ||
		errors.Is(err, windows.ERROR_LOCK_VIOLATION)
}

func writeDump(process windows.Handle, pid, tid uint32, record exceptionRecord, path string) error {
	dumpMutex.Lock()
	defer dumpMutex.Unlock()
	thread, err := windows.OpenThread(windows.THREAD_GET_CONTEXT|windows.THREAD_QUERY_INFORMATION, false, tid)
	if err != nil {
		return fmt.Errorf("open exception thread: %w", err)
	}
	defer windows.CloseHandle(thread)
	// x64 CONTEXT is 1232 bytes and must be 16-byte aligned. ContextFlags is
	// at offset 48. CONTEXT_FULL requests control/integer/floating registers.
	storage := make([]byte, 1232+16)
	base := uintptr(unsafe.Pointer(&storage[0]))
	offset := (16 - base%16) % 16
	contextPointer := unsafe.Pointer(&storage[offset])
	*(*uint32)(unsafe.Add(contextPointer, 48)) = 0x0010000B
	if _, err := boolCall(getThreadContext, uintptr(thread), uintptr(contextPointer)); err != nil {
		return fmt.Errorf("read exception thread context: %w", err)
	}
	// The exception record and pointers live in this debugger, while the
	// context describes the stopped target thread. Do not follow a chained
	// target pointer as though it belonged to the debugger address space.
	record.Record = 0
	pointers := exceptionPointers{Record: &record, Context: contextPointer}
	var pinned runtime.Pinner
	pinned.Pin(&record)
	pinned.Pin(&pointers)
	pinned.Pin(&storage[0])
	defer pinned.Unpin()
	var information miniDumpExceptionInformation
	binary.LittleEndian.PutUint32(information[:4], tid)
	binary.LittleEndian.PutUint64(information[4:12], uint64(uintptr(unsafe.Pointer(&pointers))))
	file, err := os.CreateTemp(filepath.Dir(path), ".dump-*.tmp")
	if err != nil {
		return err
	}
	temporary := file.Name()
	defer os.Remove(temporary)
	// MiniDumpNormal | MiniDumpWithThreadInfo. No full heap and no automatic
	// upload; even this small dump can contain sensitive stack values.
	_, dumpErr := boolCall(miniDumpWriteDump, uintptr(process), uintptr(pid), file.Fd(), 0x1000,
		uintptr(unsafe.Pointer(&information)), 0, 0)
	runtime.KeepAlive(storage)
	runtime.KeepAlive(record)
	runtime.KeepAlive(pointers)
	runtime.KeepAlive(information)
	syncErr := file.Sync()
	closeErr := file.Close()
	if err := errors.Join(dumpErr, syncErr, closeErr); err != nil {
		return fmt.Errorf("write minidump: %w", err)
	}
	return renameWithRetry(temporary, path, checkpointRetry)
}
