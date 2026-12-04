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
	lock, err := acquireInstallLock(root)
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
	fixture := t.TempDir()
	root := filepath.Join(fixture, "Missing Parent", "Product")
	lock, err := acquireInstallLock(root)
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
	second, err := acquireInstallLock(root)
	if err != nil {
		t.Fatal(err)
	}
	second.close()
}

func TestInstallLockResolvesJunctionAliases(t *testing.T) {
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
	lock, err := acquireInstallLock(root)
	if err != nil {
		t.Fatal(err)
	}
	defer lock.close()
	assertInstallBusy(t, filepath.Join(alias, "product"))
}

func TestInstallLocksAllowDifferentRoots(t *testing.T) {
	fixture := t.TempDir()
	first, err := acquireInstallLock(filepath.Join(fixture, "first"))
	if err != nil {
		t.Fatal(err)
	}
	defer first.close()
	second, err := acquireInstallLock(filepath.Join(fixture, "second"))
	if err != nil {
		t.Fatal(err)
	}
	second.close()
}

func TestInstallLockWorker(t *testing.T) {
	root := os.Getenv("CHAST_TEST_INSTALL_LOCK_ROOT")
	if root == "" {
		return
	}
	lock, err := acquireInstallLock(root)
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
	lock, err := acquireInstallLock(root)
	if err != nil {
		t.Fatalf("lock survived owner termination: %v", err)
	}
	lock.close()
}

func TestUninstallCleanupRetainsLockUntilChildExits(t *testing.T) {
	fixture := t.TempDir()
	root := filepath.Join(fixture, "installed")
	if err := os.Mkdir(root, 0o700); err != nil {
		t.Fatal(err)
	}
	ready := filepath.Join(fixture, "cleanup-ready")
	resume := filepath.Join(fixture, "cleanup-resume")
	lock, err := acquireInstallLock(root)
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
	child := exec.Command("powershell.exe", "-NoProfile", "-NonInteractive", "-WindowStyle", "Hidden",
		"-EncodedCommand", encodePowerShell(script))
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
	if err := os.WriteFile(resume, []byte("resume"), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := child.Wait(); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(root); !os.IsNotExist(err) {
		t.Fatalf("cleanup did not remove its test directory: %v", err)
	}
	reacquired, err := acquireInstallLock(root)
	if err != nil {
		t.Fatalf("cleanup left an active lock after exiting: %v", err)
	}
	reacquired.close()
}

func TestConcurrentInstallCannotBeOverwrittenByAnotherRollback(t *testing.T) {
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
