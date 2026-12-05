package setup

import (
	"errors"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"sync"
	"syscall"
	"testing"
	"time"

	"golang.org/x/sys/windows"
)

func assertInstallBusy(t *testing.T, root string) {
	t.Helper()
	lock, err := acquireInstallLock(root, false)
	if lock != nil {
		lock.close()
	}
	if !errors.Is(err, ErrInstallBusy) {
		t.Fatalf("expected an active install lock for %s, got %v", root, err)
	}
}

func waitInstallWorkerReady(t *testing.T, path string) {
	t.Helper()
	deadline := time.Now().Add(10 * time.Second)
	for time.Now().Before(deadline) {
		if _, err := os.Stat(path); err == nil {
			return
		}
		time.Sleep(20 * time.Millisecond)
	}
	t.Fatalf("install lock worker did not become ready: %s", path)
}

func TestInstallLockCanonicalRootSurvivesCreation(t *testing.T) {
	isolateInstallLocks(t)
	fixture := t.TempDir()
	root := filepath.Join(fixture, "Missing Parent", "Product")
	lock, err := acquireInstallLock(root, false)
	if err != nil {
		t.Fatal(err)
	}
	defer lock.close()
	if _, err := os.Stat(root); !os.IsNotExist(err) {
		t.Fatalf("lock acquisition created an install directory: %v", err)
	}
	assertInstallBusy(t, strings.ToUpper(root))
	assertInstallBusy(t, filepath.Join(root, "..", "Product"))
	if err := os.MkdirAll(root, 0o700); err != nil {
		t.Fatal(err)
	}
	assertInstallBusy(t, root)
	lock.close()
	second, err := acquireInstallLock(root, false)
	if err != nil {
		t.Fatal(err)
	}
	second.close()
}

func TestInstallLockResolvesJunctionAliases(t *testing.T) {
	isolateInstallLocks(t)
	fixture := t.TempDir()
	root := filepath.Join(fixture, "real", "product")
	if err := os.MkdirAll(root, 0o700); err != nil {
		t.Fatal(err)
	}
	alias := filepath.Join(fixture, "alias")
	if output, err := runPowerShell(fmt.Sprintf("New-Item -ItemType Junction -Path '%s' -Target '%s' | Out-Null",
		psQuote(alias), psQuote(filepath.Dir(root)))); err != nil {
		t.Fatalf("create test junction: %v (%s)", err, output)
	}
	t.Cleanup(func() { os.Remove(alias) })
	lock, err := acquireInstallLock(root, false)
	if err != nil {
		t.Fatal(err)
	}
	defer lock.close()
	assertInstallBusy(t, filepath.Join(alias, "product"))
}

func TestInstallLocksAllowDifferentRoots(t *testing.T) {
	isolateInstallLocks(t)
	fixture := t.TempDir()
	first, err := acquireInstallLock(filepath.Join(fixture, "first"), false)
	if err != nil {
		t.Fatal(err)
	}
	defer first.close()
	second, err := acquireInstallLock(filepath.Join(fixture, "second"), false)
	if err != nil {
		t.Fatal(err)
	}
	second.close()
}

func TestInstallTransactionLocksProtectSharedRegistration(t *testing.T) {
	isolateInstallLocks(t)
	for _, machine := range []bool{false, true} {
		t.Run(fmt.Sprintf("machine=%t", machine), func(t *testing.T) {
			fixture := t.TempDir()
			first, err := acquireInstallTransactionLock(Options{Root: filepath.Join(fixture, "first"), Machine: machine})
			if err != nil {
				t.Fatal(err)
			}
			defer first.close()
			other := Options{Root: filepath.Join(fixture, "second"), Machine: machine, AppID: "another-app"}
			second, err := acquireInstallTransactionLock(other)
			if second != nil {
				second.close()
			}
			if !errors.Is(err, ErrInstallBusy) {
				t.Fatalf("shared registration was not locked across roots and AppIDs: %v", err)
			}
			// Failing to acquire the shared lock must release the second root.
			rootOnly, err := acquireInstallLock(other.Root, machine)
			if err != nil {
				t.Fatalf("failed acquisition leaked the other root lock: %v", err)
			}
			rootOnly.close()
			first.close()
			second, err = acquireInstallTransactionLock(other)
			if err != nil {
				t.Fatalf("shared lock survived transaction completion: %v", err)
			}
			second.close()
		})
	}
}

func TestInstallTransactionLocksSeparateMachineAndUserScopes(t *testing.T) {
	isolateInstallLocks(t)
	fixture := t.TempDir()
	user, err := acquireInstallTransactionLock(Options{Root: filepath.Join(fixture, "user")})
	if err != nil {
		t.Fatal(err)
	}
	defer user.close()
	machine, err := acquireInstallTransactionLock(Options{Root: filepath.Join(fixture, "machine"), Machine: true})
	if err != nil {
		t.Fatalf("machine and user registration scopes interfered: %v", err)
	}
	machine.close()
}

func TestInstallLockWorker(t *testing.T) {
	root := os.Getenv("CHAST_TEST_INSTALL_LOCK_ROOT")
	if root == "" {
		return
	}
	var lock *installLock
	var err error
	if os.Getenv("CHAST_TEST_INSTALL_LOCK_TRANSACTION") == "1" {
		lock, err = acquireInstallTransactionLock(Options{Root: root})
	} else {
		lock, err = acquireInstallLock(root, false)
	}
	if err != nil {
		t.Fatal(err)
	}
	defer lock.close()
	if err := os.WriteFile(os.Getenv("CHAST_TEST_INSTALL_LOCK_READY"), []byte("ready"), 0o600); err != nil {
		t.Fatal(err)
	}
	for {
		time.Sleep(time.Second)
	}
}

func TestInstallAndUninstallBlockedUntilOwnerProcessExits(t *testing.T) {
	isolateInstallLocks(t)
	fixture := t.TempDir()
	root := filepath.Join(fixture, "installed")
	if err := os.Mkdir(root, 0o700); err != nil {
		t.Fatal(err)
	}
	host := filepath.Join(root, "chast-host.exe")
	if err := os.WriteFile(host, []byte("old host"), 0o600); err != nil {
		t.Fatal(err)
	}
	ready := filepath.Join(fixture, "worker-ready")
	worker := exec.Command(os.Args[0], "-test.run=^TestInstallLockWorker$")
	worker.Env = append(os.Environ(), "CHAST_TEST_INSTALL_LOCK_ROOT="+root, "CHAST_TEST_INSTALL_LOCK_READY="+ready)
	worker.SysProcAttr = &syscall.SysProcAttr{HideWindow: true}
	if err := worker.Start(); err != nil {
		t.Fatal(err)
	}
	defer func() {
		worker.Process.Kill()
		worker.Wait()
	}()
	waitInstallWorkerReady(t, ready)
	archive := filepath.Join(fixture, "release.zip")
	makeOrderedZip(t, archive, []string{"chast-host.exe"})
	err := Install(openZip(t, archive), Options{Root: root, LogPath: filepath.Join(fixture, "install.log")})
	if !errors.Is(err, ErrInstallBusy) {
		t.Fatalf("concurrent install did not stop before preflight: %v", err)
	}
	err = Uninstall(Options{Root: root, LogPath: filepath.Join(fixture, "uninstall.log")})
	if !errors.Is(err, ErrInstallBusy) {
		t.Fatalf("concurrent uninstall did not stop before preflight: %v", err)
	}
	if body, err := os.ReadFile(host); err != nil || string(body) != "old host" {
		t.Fatalf("a competing operation changed the installation: %q, %v", body, err)
	}
	if err := worker.Process.Kill(); err != nil {
		t.Fatal(err)
	}
	worker.Wait()
	lock, err := acquireInstallLock(root, false)
	if err != nil {
		t.Fatalf("lock survived owner termination: %v", err)
	}
	lock.close()
}

func TestUninstallCleanupRetainsLockUntilChildExits(t *testing.T) {
	isolateInstallLocks(t)
	t.Run("root", func(t *testing.T) { testCleanupLockInheritance(t, false) })
	t.Run("transaction", func(t *testing.T) { testCleanupLockInheritance(t, true) })
}

func testCleanupLockInheritance(t *testing.T, transaction bool) {
	fixture := t.TempDir()
	root := filepath.Join(fixture, "installed")
	if err := os.Mkdir(root, 0o700); err != nil {
		t.Fatal(err)
	}
	ready := filepath.Join(fixture, "cleanup-ready")
	resume := filepath.Join(fixture, "cleanup-resume")
	var lock *installLock
	var err error
	if transaction {
		lock, err = acquireInstallTransactionLock(Options{Root: root})
	} else {
		lock, err = acquireInstallLock(root, false)
	}
	if err != nil {
		t.Fatal(err)
	}
	defer lock.close()
	script := fmt.Sprintf(
		"[System.IO.File]::WriteAllText('%s', 'ready')\n"+
			"while (-not (Test-Path -LiteralPath '%s')) { Start-Sleep -Milliseconds 20 }\n"+
			"$target = [System.IO.Path]::GetFullPath('%s')\n"+
			"$allowed = [System.IO.Path]::GetFullPath('%s') + [System.IO.Path]::DirectorySeparatorChar\n"+
			"if (-not $target.StartsWith($allowed, [StringComparison]::OrdinalIgnoreCase)) { throw 'Invalid test cleanup target' }\n"+
			"Remove-Item -LiteralPath $target -Recurse -Force -ErrorAction Stop\n",
		psQuote(ready), psQuote(resume), psQuote(root), psQuote(fixture))
	child := exec.Command("powershell.exe", "-NoProfile", "-NonInteractive",
		"-EncodedCommand", encodePowerShell(script))
	child.SysProcAttr = &syscall.SysProcAttr{HideWindow: true, CreationFlags: 0x08000000 | 0x00000200}
	if err := lock.startCleanup(child); err != nil {
		t.Fatal(err)
	}
	defer func() {
		child.Process.Kill()
		child.Wait()
	}()
	waitInstallWorkerReady(t, ready)
	lock.close()
	assertInstallBusy(t, root)
	other := Options{Root: root}
	contender, err := acquireInstallTransactionLock(other)
	if contender != nil {
		contender.close()
	}
	if !errors.Is(err, ErrInstallBusy) {
		t.Fatalf("cleanup did not retain the root lock: %v", err)
	}
	if transaction {
		separate, err := acquireInstallTransactionLock(Options{Root: filepath.Join(fixture, "other")})
		if err != nil {
			t.Fatalf("file-only cleanup retained completed registration work: %v", err)
		}
		separate.close()
	}
	if err := os.WriteFile(resume, []byte("resume"), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := child.Wait(); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(root); !os.IsNotExist(err) {
		t.Fatalf("cleanup did not remove its test directory: %v", err)
	}
	reacquired, err := acquireInstallTransactionLock(other)
	if err != nil {
		t.Fatalf("cleanup left an active lock after exiting: %v", err)
	}
	reacquired.close()
}

func TestDifferentRootInstallAndUninstallBlockedByOwnerProcess(t *testing.T) {
	isolateInstallLocks(t)
	fixture := t.TempDir()
	root := filepath.Join(fixture, "owner")
	ready := filepath.Join(fixture, "ready")
	worker := exec.Command(os.Args[0], "-test.run=^TestInstallLockWorker$")
	worker.Env = append(os.Environ(), "CHAST_TEST_INSTALL_LOCK_ROOT="+root,
		"CHAST_TEST_INSTALL_LOCK_READY="+ready, "CHAST_TEST_INSTALL_LOCK_TRANSACTION=1")
	worker.SysProcAttr = &syscall.SysProcAttr{HideWindow: true}
	if err := worker.Start(); err != nil {
		t.Fatal(err)
	}
	defer func() {
		worker.Process.Kill()
		worker.Wait()
	}()
	waitInstallWorkerReady(t, ready)
	archive := filepath.Join(fixture, "payload.zip")
	makeOrderedZip(t, archive, []string{"chast_viewer.exe"})
	opts := Options{Root: filepath.Join(fixture, "contender"), AppID: "another-app", LogPath: filepath.Join(fixture, "contender.log")}
	if err := Install(openZip(t, archive), opts); !errors.Is(err, ErrInstallBusy) {
		t.Fatalf("different root install passed a live shared lock: %v", err)
	}
	if err := Uninstall(opts); !errors.Is(err, ErrInstallBusy) {
		t.Fatalf("different root uninstall passed a live shared lock: %v", err)
	}
	if _, err := os.Stat(opts.Root); !os.IsNotExist(err) {
		t.Fatalf("blocked contender created its install root: %v", err)
	}
	if err := worker.Process.Kill(); err != nil {
		t.Fatal(err)
	}
	worker.Wait()
	lock, err := acquireInstallTransactionLock(opts)
	if err != nil {
		t.Fatalf("shared lock survived owner process exit: %v", err)
	}
	lock.close()
}

func TestConcurrentInstallCannotBeOverwrittenByAnotherRollback(t *testing.T) {
	isolateInstallLocks(t)
	stubInstallPreflight(t)
	fixture := t.TempDir()
	root := filepath.Join(fixture, "installed")
	if err := os.Mkdir(root, 0o700); err != nil {
		t.Fatal(err)
	}
	for _, name := range []string{"chast-host.exe", "chast_viewer.exe", "chast-setup.exe", "blocked.dll"} {
		if err := os.WriteFile(filepath.Join(root, name), []byte("old release"), 0o600); err != nil {
			t.Fatal(err)
		}
	}
	blockedPath, err := windows.UTF16PtrFromString(filepath.Join(root, "blocked.dll"))
	if err != nil {
		t.Fatal(err)
	}
	locked, err := windows.CreateFile(blockedPath, windows.GENERIC_READ, windows.FILE_SHARE_READ, nil, windows.OPEN_EXISTING, windows.FILE_ATTRIBUTE_NORMAL, 0)
	if err != nil {
		t.Fatal(err)
	}
	defer windows.CloseHandle(locked)
	firstArchive := filepath.Join(fixture, "first.zip")
	secondArchive := filepath.Join(fixture, "second.zip")
	makeOrderedZip(t, firstArchive, []string{"chast-host.exe", "blocked.dll"})
	makeOrderedZip(t, secondArchive, []string{"chast-host.exe", "chast_viewer.exe"})
	firstPayload := openZip(t, firstArchive)
	secondPayload := openZip(t, secondArchive)
	installerPath := filepath.Join(fixture, "installer.bin")
	if err := os.WriteFile(installerPath, []byte("new installer"), 0o600); err != nil {
		t.Fatal(err)
	}
	installer, err := os.Open(installerPath)
	if err != nil {
		t.Fatal(err)
	}
	defer installer.Close()
	paused := make(chan struct{})
	resume := make(chan struct{})
	var unblock sync.Once
	defer unblock.Do(func() { close(resume) })
	firstDone := make(chan error, 1)
	firstOptions := Options{Root: root, Version: "2.0.0", SourceFile: installer, LogPath: filepath.Join(fixture, "first.log")}
	firstOptions.Logf = func(format string, args ...any) {
		if format == "installed %s" && len(args) == 1 && args[0] == filepath.Join(root, "chast-host.exe") {
			close(paused)
			<-resume
		}
	}
	go func() { firstDone <- Install(firstPayload, firstOptions) }()
	select {
	case <-paused:
	case <-time.After(10 * time.Second):
		t.Fatal("first installer did not reach its controlled pause")
	}
	secondOptions := Options{Root: root, Version: "3.0.0", SourceFile: installer, LogPath: filepath.Join(fixture, "second.log")}
	if err := Install(secondPayload, secondOptions); !errors.Is(err, ErrInstallBusy) {
		t.Fatalf("another installation started before rollback finished: %v", err)
	}
	unblock.Do(func() { close(resume) })
	select {
	case err := <-firstDone:
		if err == nil || !strings.Contains(err.Error(), "blocked.dll") {
			t.Fatalf("controlled first install failure = %v", err)
		}
	case <-time.After(10 * time.Second):
		t.Fatal("first installer did not finish its rollback")
	}
	for _, name := range []string{"chast-host.exe", "chast_viewer.exe"} {
		if body, err := os.ReadFile(filepath.Join(root, name)); err != nil || string(body) != "old release" {
			t.Fatalf("%s after rollback = %q, %v", name, body, err)
		}
	}
	if err := Install(secondPayload, secondOptions); err != nil {
		t.Fatalf("retry after rollback did not succeed: %v", err)
	}
	for _, name := range []string{"chast-host.exe", "chast_viewer.exe"} {
		if body, err := os.ReadFile(filepath.Join(root, name)); err != nil || string(body) != "new release" {
			t.Fatalf("%s after successful retry = %q, %v", name, body, err)
		}
	}
}

const testInstallLockDirEnv = "CHAST_TEST_INSTALL_LOCK_DIR"

// TestMain keeps every test, and every worker subprocess it starts, off the
// real machine-wide and per-user install locks: a real installer or an
// overlapping test run must neither block these tests nor be blocked by them.
func TestMain(m *testing.M) {
	created := ""
	if os.Getenv(testInstallLockDirEnv) == "" {
		dir, err := os.MkdirTemp("", "chast-install-locks-")
		if err != nil {
			fmt.Fprintln(os.Stderr, err)
			os.Exit(1)
		}
		os.Setenv(testInstallLockDirEnv, dir)
		created = dir
	}
	installLockDirectory = testInstallLockDirectory
	code := m.Run()
	if created != "" {
		os.RemoveAll(created)
	}
	os.Exit(code)
}

func testInstallLockDirectory(machine bool) (string, error) {
	scope := "user"
	if machine {
		scope = "machine"
	}
	dir := filepath.Join(os.Getenv(testInstallLockDirEnv), scope)
	return dir, os.MkdirAll(dir, 0o700)
}

// isolateInstallLocks gives one test, and the workers it starts with
// os.Environ(), lock directories no other test or process uses.
func isolateInstallLocks(t *testing.T) {
	t.Helper()
	t.Setenv(testInstallLockDirEnv, t.TempDir())
}

func TestInstallLocksAreScopedFiles(t *testing.T) {
	isolateInstallLocks(t)
	fixture := t.TempDir()
	for _, machine := range []bool{false, true} {
		lock, err := acquireInstallTransactionLock(Options{Root: filepath.Join(fixture, "root"), Machine: machine})
		if err != nil {
			t.Fatal(err)
		}
		dir, err := installLockDirectory(machine)
		if err != nil {
			t.Fatal(err)
		}
		held, err := filepath.Glob(filepath.Join(dir, ".chast-install-*.lock"))
		if err != nil || len(held) != 2 {
			t.Fatalf("machine=%t: expected a root and a registration lock file, got %v %v", machine, held, err)
		}
		lock.close()
		// Delete-on-close: a released lock leaves nothing to squat or clean.
		if left, _ := filepath.Glob(filepath.Join(dir, ".chast-install-*.lock")); len(left) != 0 {
			t.Fatalf("machine=%t: released locks left files: %v", machine, left)
		}
	}
}

func TestInstallLockDirectoryRefusesLinksAndUntrustedWriters(t *testing.T) {
	fixture := t.TempDir()
	user, err := windows.GetCurrentProcessToken().GetTokenUser()
	if err != nil {
		t.Fatal(err)
	}
	private := filepath.Join(fixture, "private")
	if err := createPrivateDirectory(private); err != nil {
		t.Fatal(err)
	}
	if err := plainLockDirectory(private); err != nil {
		t.Fatalf("private per-user lock directory refused: %v", err)
	}
	descriptor, err := windows.GetNamedSecurityInfo(private, windows.SE_FILE_OBJECT, windows.DACL_SECURITY_INFORMATION)
	if err != nil {
		t.Fatal(err)
	}
	if control, _, err := descriptor.Control(); err != nil || control&windows.SE_DACL_PROTECTED == 0 ||
		!strings.Contains(descriptor.String(), user.User.Sid.String()) || strings.Contains(descriptor.String(), ";;;BU)") {
		t.Fatalf("per-user lock directory DACL: %s", descriptor.String())
	}
	// The machine scope trusts only SYSTEM, Administrators and TrustedInstaller
	// as writers, so a directory a regular user can write is refused.
	if err := trustedWriterACL(private); err == nil {
		t.Fatal("machine lock directory writable by a regular user was accepted")
	}
	alias := filepath.Join(fixture, "alias")
	if output, err := runPowerShell(fmt.Sprintf("New-Item -ItemType Junction -Path '%s' -Target '%s' | Out-Null",
		psQuote(alias), psQuote(private))); err != nil {
		t.Fatalf("create test junction: %v (%s)", err, output)
	}
	t.Cleanup(func() { os.Remove(alias) })
	if err := plainLockDirectory(alias); err == nil || !strings.Contains(err.Error(), "not a plain directory") {
		t.Fatalf("junction lock directory was accepted: %v", err)
	}
}

func TestDefaultInstallLockDirectories(t *testing.T) {
	fixture := t.TempDir()
	stubKnownFolder(t, windows.FOLDERID_LocalAppData, filepath.Join(fixture, "local"))
	stubKnownFolder(t, windows.FOLDERID_ProgramFiles, filepath.Join(fixture, "programs"))
	if err := os.MkdirAll(filepath.Join(fixture, "programs"), 0o700); err != nil {
		t.Fatal(err)
	}
	dir, err := defaultInstallLockDirectory(false)
	if err != nil || dir != filepath.Join(fixture, "local", "chast", "install-locks") {
		t.Fatalf("per-user lock directory = %q, %v", dir, err)
	}
	// A "Program Files" that a regular user owns could be squatted, so the
	// machine scope refuses it instead of creating locks there.
	if !IsElevated() {
		if _, err := defaultInstallLockDirectory(true); err == nil || !strings.Contains(err.Error(), "refusing the install lock directory") {
			t.Fatalf("user-owned machine lock directory accepted: %v", err)
		}
	}
}
