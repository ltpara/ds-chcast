package processdiag

import (
	"context"
	"crypto/rand"
	"encoding/binary"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strconv"
	"strings"
	"syscall"
	"testing"
	"time"
	"unsafe"

	"golang.org/x/sys/windows"
)

func TestDebuggerABI(t *testing.T) {
	if unsafe.Sizeof(debugEvent{}) != 176 || unsafe.Offsetof(debugEvent{}.Data) != 16 ||
		unsafe.Sizeof(exceptionRecord{}) != 152 || unsafe.Sizeof(miniDumpExceptionInformation{}) != 16 ||
		unsafe.Sizeof(exceptionPointers{}) != 16 {
		t.Fatal("Windows x64 debug structures do not match the native ABI")
	}
}

func TestWindowsDebuggerNativeABI(t *testing.T) {
	binary := os.Getenv("CHAST_TEST_CRASH_FIXTURE")
	if binary == "" {
		t.Skip("opt-in native ABI fixture is not configured")
	}
	cmd := exec.Command(binary, "abi", "unused")
	cmd.SysProcAttr = &syscall.SysProcAttr{HideWindow: true}
	data, err := cmd.Output()
	if err != nil {
		t.Fatal(err)
	}
	var layout struct {
		DebugEvent, DebugUnion, ExceptionRecord, DumpInfo, DumpPointers, Context, ContextAlignment, ContextFlags int
	}
	if err := json.Unmarshal(data, &layout); err != nil {
		t.Fatal(err)
	}
	if layout.DebugEvent != int(unsafe.Sizeof(debugEvent{})) || layout.DebugUnion != int(unsafe.Offsetof(debugEvent{}.Data)) ||
		layout.ExceptionRecord != int(unsafe.Sizeof(exceptionRecord{})) || layout.DumpInfo != 16 || layout.DumpPointers != 4 ||
		layout.Context != 1232 || layout.ContextAlignment != 16 || layout.ContextFlags != 48 {
		t.Fatalf("native ABI disagrees: %+v", layout)
	}
}

func debuggerFixture(t *testing.T, mode string) (*exec.Cmd, windows.Handle, string) {
	t.Helper()
	return debuggerFixtureWith(t, mode, false)
}

// debuggerFixtureWith optionally creates the fixture with CREATE_SUSPENDED,
// the way a launcher hands a not-yet-running process to the observer.
func debuggerFixtureWith(t *testing.T, mode string, suspended bool) (*exec.Cmd, windows.Handle, string) {
	t.Helper()
	binary := os.Getenv("CHAST_TEST_CRASH_FIXTURE")
	if binary == "" {
		t.Skip("opt-in native crash fixture is not configured")
	}
	var flags uint32
	if suspended {
		flags = windows.CREATE_SUSPENDED
	}
	var nonce [16]byte
	if _, err := rand.Read(nonce[:]); err != nil {
		t.Fatal(err)
	}
	gateName := fmt.Sprintf(`Local\chast-diagnostic-test-%x`, nonce[:])
	encoded, err := windows.UTF16PtrFromString(gateName)
	if err != nil {
		t.Fatal(err)
	}
	gate, err := windows.CreateEvent(nil, 1, 0, encoded)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { windows.CloseHandle(gate) })
	cmd := exec.Command(binary, mode, gateName)
	cmd.SysProcAttr = &syscall.SysProcAttr{HideWindow: true, CreationFlags: flags}
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = cmd.Process.Kill() })
	root := t.TempDir()
	if artifacts := os.Getenv("CHAST_TEST_DIAGNOSTIC_ARTIFACTS"); artifacts != "" {
		root, err = os.MkdirTemp(artifacts, mode+"-")
		if err != nil {
			t.Fatal(err)
		}
	}
	return cmd, gate, root
}

func readReport(t *testing.T, session *Session) Report {
	t.Helper()
	data, err := os.ReadFile(session.Path)
	if err != nil {
		t.Fatal(err)
	}
	var report Report
	if err := json.Unmarshal(data, &report); err != nil {
		t.Fatal(err)
	}
	return report
}

func TestWindowsDebuggerEvidence(t *testing.T) {
	for _, test := range []struct {
		mode  string
		code  uint32
		crash bool
		dump  bool
	}{
		{"normal", 0, false, false},
		{"exit-code", 37, false, false},
		{"spawn-child", 0, false, false},
		{"handled", 0, false, true},
		{"breakpoint", 0, false, false},
		{"storm", 0, false, false},
		{"access-violation", 0xc0000005, true, true},
		{"access-violation", 0xc0000005, true, false},
		{"fail-fast", 0xc0000602, true, true},
	} {
		t.Run(fmt.Sprintf("%s/dump=%t", test.mode, test.dump), func(t *testing.T) {
			cmd, gate, root := debuggerFixture(t, test.mode)
			ctx, cancel := context.WithTimeout(context.Background(), 20*time.Second)
			defer cancel()
			session, err := Attach(ctx, uint32(cmd.Process.Pid), Options{OutputDir: root, CaptureDump: test.dump})
			if err != nil {
				t.Fatal(err)
			}
			t.Cleanup(func() {
				if err := session.Close(); err != nil {
					t.Error(err)
				}
			})
			if err := windows.SetEvent(gate); err != nil {
				t.Fatal(err)
			}
			if err := session.Wait(ctx); err != nil {
				t.Fatal(err)
			}
			_ = cmd.Wait()
			report := readReport(t, session)
			if report.PID != uint32(cmd.Process.Pid) || report.State != "exited" || report.ExitCode == nil ||
				*report.ExitCode != test.code || uint32(cmd.ProcessState.ExitCode()) != test.code ||
				report.EndedAt == nil || report.ExecutableSHA256 == "" {
				t.Fatalf("incorrect target exit evidence: %+v", report)
			}
			crashes := 0
			for _, exception := range report.Exceptions {
				if exception.DumpError != "" {
					t.Fatalf("dump failure: %s", exception.DumpError)
				}
				if !exception.FirstChance {
					crashes++
					if test.dump {
						if exception.Dump == "" {
							t.Fatal("missing second-chance dump")
						}
						verifyDump(t, filepath.Join(session.Directory, exception.Dump), test.code, exception.ThreadID)
					}
				}
				if (exception.FirstChance || !test.dump) && exception.Dump != "" {
					t.Fatal("dump without an opted-in second-chance exception")
				}
			}
			if (crashes > 0) != test.crash {
				t.Fatalf("crash classification: %+v", report)
			}
			if test.mode == "handled" && (len(report.Exceptions) != 1 || !report.Exceptions[0].FirstChance || report.Exceptions[0].Code != "0xE0424242") {
				t.Fatalf("handled first-chance exception was not preserved: %+v", report)
			}
			if test.mode == "breakpoint" && (len(report.Exceptions) != 1 || !report.Exceptions[0].FirstChance || report.Exceptions[0].Code != "0x80000003") {
				t.Fatalf("application breakpoint was swallowed as the debugger's attach breakpoint: %+v", report)
			}
			if test.mode == "storm" && (len(report.Exceptions) != maxFirstChanceRecords || report.DroppedFirstChance != 200-maxFirstChanceRecords) {
				t.Fatalf("first-chance storm was not bounded: %+v", report)
			}
			if test.mode == "access-violation" && report.Exceptions[len(report.Exceptions)-1].Module == "" {
				t.Fatal("missing faulting module mapping")
			}
			verifyPrivateACL(t, session.Directory)
			t.Logf("verified PID=%d exit=%s exceptions=%d; evidence=%s", report.PID, report.ExitCodeHex, len(report.Exceptions), session.Path)
		})
	}
}

func verifyDump(t *testing.T, path string, expectedCode, expectedTID uint32) {
	t.Helper()
	data, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	if len(data) < 32 || string(data[:4]) != "MDMP" {
		t.Fatal("invalid minidump header")
	}
	count := binary.LittleEndian.Uint32(data[8:12])
	directory := binary.LittleEndian.Uint32(data[12:16])
	found := false
	threads, threadInfo := false, false
	for i := uint32(0); i < count; i++ {
		offset := uint64(directory) + uint64(i)*12
		if offset+12 > uint64(len(data)) {
			t.Fatal("invalid dump stream directory")
		}
		entry := data[offset : offset+12]
		kind := binary.LittleEndian.Uint32(entry[:4])
		threads = threads || kind == 3
		threadInfo = threadInfo || kind == 17
		if kind == 9 {
			t.Fatal("full-memory stream must not be enabled")
		}
		if kind != 6 {
			continue
		}
		rva := uint64(binary.LittleEndian.Uint32(entry[8:12]))
		if rva+168 > uint64(len(data)) {
			t.Fatal("truncated exception stream")
		}
		stream := data[rva : rva+168]
		if binary.LittleEndian.Uint32(stream[:4]) != expectedTID || binary.LittleEndian.Uint32(stream[8:12]) != expectedCode {
			t.Fatal("minidump contains the wrong exception or thread")
		}
		contextSize := uint64(binary.LittleEndian.Uint32(stream[160:164]))
		contextRVA := uint64(binary.LittleEndian.Uint32(stream[164:168]))
		if contextSize < 256 || contextRVA+contextSize > uint64(len(data)) {
			t.Fatal("missing exception context")
		}
		if expectedCode == 0xc0000005 {
			faultAddress := binary.LittleEndian.Uint64(stream[24:32])
			rip := binary.LittleEndian.Uint64(data[contextRVA+248 : contextRVA+256])
			if rip != faultAddress {
				t.Fatal("access-violation context does not identify the faulting instruction")
			}
		}
		found = true
	}
	if !found {
		t.Fatal("dump has no exception stream")
	}
	if !threads || !threadInfo {
		t.Fatal("dump is missing thread or thread-info streams")
	}
}

func verifyPrivateACL(t *testing.T, path string) {
	t.Helper()
	sd, err := windows.GetNamedSecurityInfo(path, windows.SE_FILE_OBJECT, windows.DACL_SECURITY_INFORMATION)
	if err != nil {
		t.Fatal(err)
	}
	control, _, err := sd.Control()
	if err != nil || control&windows.SE_DACL_PROTECTED == 0 {
		t.Fatal("diagnostic directory has an inherited DACL")
	}
	user, err := windows.GetCurrentProcessToken().GetTokenUser()
	if err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(sd.String(), user.User.Sid.String()) || strings.Contains(sd.String(), ";;;WD)") || strings.Contains(sd.String(), ";;;BU)") {
		t.Fatalf("unexpected diagnostic ACL: %s", sd.String())
	}
}

func TestWindowsDebuggerTimeoutDetachesWithoutKilling(t *testing.T) {
	cmd, _, root := debuggerFixture(t, "wait")
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	session, err := Attach(ctx, uint32(cmd.Process.Pid), Options{OutputDir: root})
	if err != nil {
		t.Fatal(err)
	}
	cancel()
	if err := session.Wait(context.Background()); err != nil {
		t.Fatal(err)
	}
	report := readReport(t, session)
	if report.State != "detached" || report.ExitCode != nil {
		t.Fatalf("incorrect detach evidence: %+v", report)
	}
	process, err := windows.OpenProcess(windows.PROCESS_QUERY_LIMITED_INFORMATION, false, uint32(cmd.Process.Pid))
	if err != nil {
		t.Fatal(err)
	}
	defer windows.CloseHandle(process)
	var exit uint32
	if err := windows.GetExitCodeProcess(process, &exit); err != nil || exit != 259 {
		t.Fatalf("detaching killed target: code=%d err=%v", exit, err)
	}
	// Another attachment proves the original debug port was released.
	second, err := Attach(context.Background(), uint32(cmd.Process.Pid), Options{OutputDir: root})
	if err != nil {
		t.Fatal(err)
	}
	if err := second.Close(); err != nil {
		t.Fatal(err)
	}
	_ = cmd.Process.Kill()
	_ = cmd.Wait()
}

func TestWindowsDebuggerObserverExitFixture(t *testing.T) {
	value := os.Getenv("CHAST_DIAGNOSTIC_OBSERVER_FIXTURE_PID")
	if value == "" {
		t.Skip("internal observer-exit subprocess only")
	}
	pid, err := strconv.ParseUint(value, 10, 32)
	if err != nil {
		t.Fatal(err)
	}
	if os.Getenv("CHAST_DIAGNOSTIC_OBSERVER_FIXTURE_EXIT") == "attached" {
		// End the whole observer process the moment DebugActiveProcess has
		// returned, before any debug event is continued. This is the window
		// in which a default DEBUG_KILL_ON_CLOSE debug object kills the target.
		testHookAttached = func() { os.Exit(0) }
	}
	_, err = Attach(context.Background(), uint32(pid), Options{OutputDir: os.Getenv("CHAST_DIAGNOSTIC_OBSERVER_FIXTURE_OUT")})
	if err != nil {
		t.Fatal(err)
	}
	// Deliberately bypass Session.Close and Go cleanup. Windows must detach
	// the live owned fixture when this entire debugger process exits.
	os.Exit(0)
}

func TestWindowsDebuggerObserverExitDoesNotKillTarget(t *testing.T) {
	for _, exitPoint := range []string{"ready", "attached"} {
		t.Run(exitPoint, func(t *testing.T) { testObserverExitDoesNotKillTarget(t, exitPoint) })
	}
}

func testObserverExitDoesNotKillTarget(t *testing.T, exitPoint string) {
	cmd, _, root := debuggerFixture(t, "wait")
	self, err := os.Executable()
	if err != nil {
		t.Fatal(err)
	}
	child := exec.Command(self, "-test.run=^TestWindowsDebuggerObserverExitFixture$")
	child.SysProcAttr = &syscall.SysProcAttr{HideWindow: true}
	child.Env = append(os.Environ(), "CHAST_DIAGNOSTIC_OBSERVER_FIXTURE_PID="+strconv.Itoa(cmd.Process.Pid),
		"CHAST_DIAGNOSTIC_OBSERVER_FIXTURE_OUT="+root, "CHAST_DIAGNOSTIC_OBSERVER_FIXTURE_EXIT="+exitPoint)
	if data, err := child.CombinedOutput(); err != nil {
		t.Fatalf("observer helper: %v\n%s", err, data)
	}
	process, err := windows.OpenProcess(windows.PROCESS_QUERY_LIMITED_INFORMATION, false, uint32(cmd.Process.Pid))
	if err != nil {
		t.Fatal(err)
	}
	defer windows.CloseHandle(process)
	var exit uint32
	if err := windows.GetExitCodeProcess(process, &exit); err != nil || exit != 259 {
		t.Fatalf("observer exit killed target: code=%d err=%v", exit, err)
	}
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	session, err := Attach(ctx, uint32(cmd.Process.Pid), Options{OutputDir: root})
	if err != nil {
		t.Fatal(err)
	}
	if err := session.Close(); err != nil {
		t.Fatal(err)
	}
	_ = cmd.Process.Kill()
	_ = cmd.Wait()
}

func TestWindowsDebuggerThreadExitPreservesObserverHandles(t *testing.T) {
	cmd, gate, root := debuggerFixture(t, "thread-churn")
	ctx, cancel := context.WithTimeout(context.Background(), 20*time.Second)
	defer cancel()
	session, err := Attach(ctx, uint32(cmd.Process.Pid), Options{OutputDir: root})
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() {
		if err := session.Close(); err != nil {
			t.Error(err)
		}
	})
	var events []windows.Handle
	t.Cleanup(func() {
		for _, handle := range events {
			windows.CloseHandle(handle)
		}
	})
	if err := windows.SetEvent(gate); err != nil {
		t.Fatal(err)
	}
allocate:
	for i := 0; i < 512; i++ {
		select {
		case <-session.done:
			break allocate
		case <-ctx.Done():
			t.Fatal("thread-churn fixture timed out")
		default:
		}
		handle, err := windows.CreateEvent(nil, 1, 0, nil)
		if err != nil {
			t.Fatal(err)
		}
		events = append(events, handle)
		time.Sleep(2 * time.Millisecond)
	}
	if err := session.Wait(ctx); err != nil {
		t.Fatal(err)
	}
	_ = cmd.Wait()
	for _, handle := range events {
		if err := windows.SetEvent(handle); err != nil {
			t.Fatalf("debug thread exit corrupted an observer-owned event: %v", err)
		}
	}
	report := readReport(t, session)
	if report.ExitCode == nil || *report.ExitCode != 0 {
		t.Fatalf("thread-churn exit: %+v", report)
	}
	t.Logf("128 target threads exited; %d observer-owned events remain valid", len(events))
}

func TestDebugNotificationClassification(t *testing.T) {
	for _, test := range []struct {
		code        uint32
		firstChance bool
		status      uint32
		suppressed  bool
	}{
		{dbgPrintExceptionC, true, dbgContinue, true},
		{dbgPrintExceptionWideC, true, dbgContinue, true},
		{msvcSetThreadName, true, dbgExceptionNotHandled, true},
		// An unhandled thread-naming or debug-string exception ends the
		// target, so its second chance is crash evidence like any other.
		{msvcSetThreadName, false, 0, false},
		{dbgPrintExceptionWideC, false, 0, false},
		{exceptionBreakpoint, true, 0, false},
		{0xC0000005, true, 0, false},
		{0xE0424242, true, 0, false},
	} {
		status, suppressed := debugNotification(test.code, test.firstChance)
		if status != test.status || suppressed != test.suppressed {
			t.Errorf("code 0x%08X first=%t: status=0x%08X suppressed=%t", test.code, test.firstChance, status, suppressed)
		}
	}
}

// TestWindowsDebuggerNotificationFixture is the target side of
// TestWindowsDebuggerSuppressesNotifications. It runs only as a subprocess.
func TestWindowsDebuggerNotificationFixture(t *testing.T) {
	gateName := os.Getenv("CHAST_DIAGNOSTIC_NOTIFICATION_GATE")
	if gateName == "" {
		t.Skip("internal notification subprocess only")
	}
	runtime.LockOSThread()
	encoded, err := windows.UTF16PtrFromString(gateName)
	if err != nil {
		t.Fatal(err)
	}
	gate, err := windows.OpenEvent(windows.SYNCHRONIZE, false, encoded)
	if err != nil {
		t.Fatal(err)
	}
	if event, err := windows.WaitForSingleObject(gate, 30000); err != nil || event != windows.WAIT_OBJECT_0 {
		t.Fatalf("gate wait: %d %v", event, err)
	}
	// A real MSVC program wraps the thread-naming RaiseException in
	// __try/__except. Go has no SEH, and Go's vectored continue handler
	// aborts on a foreign exception raised on a Go thread. So the exception
	// is raised on a native thread and a native first vectored handler
	// resumes exactly that code, as the target's own handler would.
	raise := kernel32.NewProc("RaiseException")
	if err := raise.Find(); err != nil {
		t.Fatal(err)
	}
	// handler(EXCEPTION_POINTERS*):
	//   mov rax,[rcx]; cmp dword [rax],0x406D1388; jne search
	//   mov eax,-1 (EXCEPTION_CONTINUE_EXECUTION); ret
	//   search: xor eax,eax (EXCEPTION_CONTINUE_SEARCH); ret
	handler := []byte{0x48, 0x8B, 0x01, 0x81, 0x38, 0x88, 0x13, 0x6D, 0x40, 0x75, 0x06,
		0xB8, 0xFF, 0xFF, 0xFF, 0xFF, 0xC3, 0x31, 0xC0, 0xC3}
	// thread(LPVOID): sub rsp,40; RaiseException(0x406D1388, 0, 0, NULL);
	//   xor eax,eax; add rsp,40; ret
	thread := []byte{0x48, 0x83, 0xEC, 0x28, 0xB9, 0x88, 0x13, 0x6D, 0x40, 0x31, 0xD2,
		0x45, 0x31, 0xC0, 0x45, 0x31, 0xC9, 0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,
		0xFF, 0xD0, 0x31, 0xC0, 0x48, 0x83, 0xC4, 0x28, 0xC3}
	binary.LittleEndian.PutUint64(thread[19:27], uint64(raise.Addr()))
	stub := append(append([]byte{}, handler...), thread...)
	code, err := windows.VirtualAlloc(0, uintptr(len(stub)), windows.MEM_COMMIT|windows.MEM_RESERVE, windows.PAGE_READWRITE)
	if err != nil {
		t.Fatal(err)
	}
	if err := windows.WriteProcessMemory(windows.CurrentProcess(), code, &stub[0], uintptr(len(stub)), nil); err != nil {
		t.Fatal(err)
	}
	var previous uint32
	if err := windows.VirtualProtect(code, uintptr(len(stub)), windows.PAGE_EXECUTE_READ, &previous); err != nil {
		t.Fatal(err)
	}
	if vectored, _, _ := kernel32.NewProc("AddVectoredExceptionHandler").Call(1, code); vectored == 0 {
		t.Fatal("AddVectoredExceptionHandler failed")
	}
	createThread := kernel32.NewProc("CreateThread")
	getExitCodeThread := kernel32.NewProc("GetExitCodeThread")
	wide, _ := windows.UTF16PtrFromString("chast diagnostic wide string")
	ansi := []byte("chast diagnostic ansi string\x00")
	outputA := kernel32.NewProc("OutputDebugStringA")
	outputW := kernel32.NewProc("OutputDebugStringW")
	for i := 0; i < notificationRounds; i++ {
		outputW.Call(uintptr(unsafe.Pointer(wide)))
		outputA.Call(uintptr(unsafe.Pointer(&ansi[0])))
		native, _, err := createThread.Call(0, 0, code+uintptr(len(handler)), 0, 0, 0)
		if native == 0 {
			t.Fatal(err)
		}
		if event, err := windows.WaitForSingleObject(windows.Handle(native), 10000); err != nil || event != windows.WAIT_OBJECT_0 {
			t.Fatalf("naming thread: %d %v", event, err)
		}
		var exit uint32
		if ok, _, err := getExitCodeThread.Call(native, uintptr(unsafe.Pointer(&exit))); ok == 0 || exit != 0 {
			t.Fatalf("naming thread exit: %d %v", exit, err)
		}
		windows.CloseHandle(windows.Handle(native))
	}
	runtime.KeepAlive(ansi)
	os.Exit(0)
}

const notificationRounds = 200

func TestWindowsDebuggerSuppressesNotifications(t *testing.T) {
	self, err := os.Executable()
	if err != nil {
		t.Fatal(err)
	}
	var nonce [16]byte
	if _, err := rand.Read(nonce[:]); err != nil {
		t.Fatal(err)
	}
	gateName := fmt.Sprintf(`Local\chast-diagnostic-notify-%x`, nonce[:])
	encoded, err := windows.UTF16PtrFromString(gateName)
	if err != nil {
		t.Fatal(err)
	}
	gate, err := windows.CreateEvent(nil, 1, 0, encoded)
	if err != nil {
		t.Fatal(err)
	}
	defer windows.CloseHandle(gate)
	cmd := exec.Command(self, "-test.run=^TestWindowsDebuggerNotificationFixture$")
	cmd.SysProcAttr = &syscall.SysProcAttr{HideWindow: true}
	cmd.Env = append(os.Environ(), "CHAST_DIAGNOSTIC_NOTIFICATION_GATE="+gateName)
	var output strings.Builder
	cmd.Stdout, cmd.Stderr = &output, &output
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = cmd.Process.Kill(); _ = cmd.Wait() })
	ctx, cancel := context.WithTimeout(context.Background(), 30*time.Second)
	defer cancel()
	session, err := Attach(ctx, uint32(cmd.Process.Pid), Options{OutputDir: t.TempDir()})
	if err != nil {
		t.Fatal(err)
	}
	if err := windows.SetEvent(gate); err != nil {
		t.Fatal(err)
	}
	if err := session.Wait(ctx); err != nil {
		t.Fatal(err)
	}
	report := readReport(t, session)
	if report.State != "exited" || report.ExitCode == nil || *report.ExitCode != 0 {
		_ = cmd.Wait()
		t.Fatalf("notification fixture did not exit cleanly: %+v; output: %s", report, output.String())
	}
	for _, exception := range report.Exceptions {
		switch exception.Code {
		case "0x40010006", "0x4001000A", "0x406D1388":
			t.Fatalf("debugger notification recorded as an exception: %+v", exception)
		}
	}
	// Each round names a thread once (one suppressed first-chance event).
	// Current Windows reports both debug strings as OUTPUT_DEBUG_STRING_EVENT;
	// they are suppressed as well if delivered as exceptions.
	if report.SuppressedNotifications < notificationRounds || report.DroppedFirstChance != 0 {
		t.Fatalf("notifications consumed the first-chance budget: suppressed=%d dropped=%d recorded=%d",
			report.SuppressedNotifications, report.DroppedFirstChance, len(report.Exceptions))
	}
	t.Logf("suppressed=%d recorded=%d", report.SuppressedNotifications, len(report.Exceptions))
}

func TestWindowsDebuggerRejectsWOW64Target(t *testing.T) {
	wow64 := filepath.Join(os.Getenv("SystemRoot"), "SysWOW64", "cmd.exe")
	if _, err := os.Stat(wow64); err != nil {
		t.Skip("WOW64 is not installed")
	}
	// cmd.exe /K waits on its open stdin pipe until the test kills it.
	cmd := exec.Command(wow64, "/D", "/Q", "/K")
	cmd.SysProcAttr = &syscall.SysProcAttr{HideWindow: true}
	stdin, err := cmd.StdinPipe()
	if err != nil {
		t.Fatal(err)
	}
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { stdin.Close(); _ = cmd.Process.Kill(); _ = cmd.Wait() })
	root := t.TempDir()
	session, err := Attach(context.Background(), uint32(cmd.Process.Pid), Options{OutputDir: root})
	if err == nil {
		session.Close()
		t.Fatal("attached to a 32-bit WOW64 target")
	}
	if !errors.Is(err, ErrUnsupported) || !strings.Contains(err.Error(), "WOW64") {
		t.Fatalf("unclear WOW64 rejection: %v", err)
	}
	if entries, err := os.ReadDir(root); err != nil || len(entries) != 0 {
		t.Fatalf("rejected target left evidence: %v %v", entries, err)
	}
	process, err := windows.OpenProcess(windows.PROCESS_QUERY_INFORMATION, false, uint32(cmd.Process.Pid))
	if err != nil {
		t.Fatal(err)
	}
	defer windows.CloseHandle(process)
	var debugged int32
	if ok, _, err := kernel32.NewProc("CheckRemoteDebuggerPresent").Call(uintptr(process), uintptr(unsafe.Pointer(&debugged))); ok == 0 || debugged != 0 {
		t.Fatalf("rejected target is being debugged: %d %v", debugged, err)
	}
}

func testObserver(t *testing.T) *observer {
	t.Helper()
	directory := t.TempDir()
	return &observer{session: &Session{Directory: directory, Path: filepath.Join(directory, "debugger.json")},
		report: Report{Version: 1, State: "attaching", Exceptions: []Exception{}}}
}

// holdWithoutShareDelete opens path the way many readers do: without
// FILE_SHARE_DELETE, so replacing it fails until the handle is closed.
func holdWithoutShareDelete(t *testing.T, path string) windows.Handle {
	t.Helper()
	encoded, err := windows.UTF16PtrFromString(path)
	if err != nil {
		t.Fatal(err)
	}
	handle, err := windows.CreateFile(encoded, windows.GENERIC_READ, windows.FILE_SHARE_READ, nil, windows.OPEN_EXISTING, 0, 0)
	if err != nil {
		t.Fatal(err)
	}
	return handle
}

func TestDebuggerSaveRetriesSharingViolation(t *testing.T) {
	o := testObserver(t)
	if err := o.save(checkpointRetry); err != nil {
		t.Fatal(err)
	}
	handle := holdWithoutShareDelete(t, o.session.Path)
	released := time.AfterFunc(30*time.Millisecond, func() { windows.CloseHandle(handle) })
	defer released.Stop()
	o.report.State = "attached"
	if err := o.save(checkpointRetry); err != nil {
		t.Fatalf("save did not retry a transient sharing violation: %v", err)
	}
	if report := readReport(t, o.session); report.State != "attached" {
		t.Fatalf("retried save wrote stale evidence: %+v", report)
	}
}

func TestDebuggerCheckpointFailureIsRecordedAndNonFatal(t *testing.T) {
	o := testObserver(t)
	if err := o.save(checkpointRetry); err != nil {
		t.Fatal(err)
	}
	handle := holdWithoutShareDelete(t, o.session.Path)
	o.report.State = "attached"
	o.checkpoint()
	windows.CloseHandle(handle)
	if o.report.SaveFailures != 1 || o.report.LastSaveError == "" {
		t.Fatalf("persistent save failure was not recorded: %+v", o.report)
	}
	o.report.State = "exited"
	o.checkpoint()
	report := readReport(t, o.session)
	if report.State != "exited" || report.SaveFailures != 1 || report.LastSaveError == "" {
		t.Fatalf("later save lost the failure record: %+v", report)
	}
	if leftovers, _ := filepath.Glob(filepath.Join(o.session.Directory, ".debugger-*.tmp")); len(leftovers) != 0 {
		t.Fatalf("failed save left temporary files: %v", leftovers)
	}
}

func TestWindowsDebuggerSaveFailureDoesNotDetach(t *testing.T) {
	cmd, gate, root := debuggerFixture(t, "handled")
	ctx, cancel := context.WithTimeout(context.Background(), 20*time.Second)
	defer cancel()
	session, err := Attach(ctx, uint32(cmd.Process.Pid), Options{OutputDir: root})
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { session.Close() })
	// The handled exception's checkpoint fails; the final save after exit
	// retries until the reader goes away.
	handle := holdWithoutShareDelete(t, session.Path)
	released := time.AfterFunc(time.Second, func() { windows.CloseHandle(handle) })
	defer released.Stop()
	if err := windows.SetEvent(gate); err != nil {
		t.Fatal(err)
	}
	if err := session.Wait(ctx); err != nil {
		t.Fatal(err)
	}
	_ = cmd.Wait()
	report := readReport(t, session)
	if report.State != "exited" || report.ExitCode == nil || *report.ExitCode != 0 || len(report.Exceptions) != 1 ||
		report.SaveFailures == 0 || report.LastSaveError == "" {
		t.Fatalf("save failure detached the observer or lost evidence: %+v", report)
	}
}

func TestWindowsDebuggerObservesSuspendedStartup(t *testing.T) {
	for _, test := range []struct {
		mode  string
		code  uint32
		crash bool
	}{
		{"normal", 0, false},
		{"access-violation", 0xc0000005, true},
	} {
		t.Run(test.mode, func(t *testing.T) {
			cmd, gate, root := debuggerFixtureWith(t, test.mode, true)
			// Open the gate before the fixture runs its first instruction, so
			// the fault happens during start-up, where an attach after a normal
			// start would race with it.
			if err := windows.SetEvent(gate); err != nil {
				t.Fatal(err)
			}
			ctx, cancel := context.WithTimeout(context.Background(), 20*time.Second)
			defer cancel()
			session, err := Attach(ctx, uint32(cmd.Process.Pid), Options{OutputDir: root, CaptureDump: true, ResumeSuspendedTarget: true})
			if err != nil {
				t.Fatal(err)
			}
			t.Cleanup(func() { session.Close() })
			if err := session.Wait(ctx); err != nil {
				t.Fatal(err)
			}
			_ = cmd.Wait()
			report := readReport(t, session)
			if report.State != "exited" || report.ExitCode == nil || *report.ExitCode != test.code {
				t.Fatalf("suspended start exit evidence: %+v", report)
			}
			// The loader's start-up breakpoint is passed through unrecorded;
			// neither it nor the attach breakpoint may appear as evidence.
			if !report.LoaderBreakpoint {
				t.Fatalf("loader breakpoint was not identified: %+v", report)
			}
			crashes := 0
			for _, exception := range report.Exceptions {
				if exception.Code == "0x80000003" {
					t.Fatalf("debugger breakpoint recorded as evidence: %+v", report)
				}
				if exception.FirstChance {
					continue
				}
				crashes++
				verifyDump(t, filepath.Join(session.Directory, exception.Dump), test.code, exception.ThreadID)
			}
			if (crashes > 0) != test.crash || (!test.crash && len(report.Exceptions) != 0) {
				t.Fatalf("crash classification: %+v", report)
			}
		})
	}
}
