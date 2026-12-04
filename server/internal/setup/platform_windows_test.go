//go:build windows

package setup

import (
	"flag"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"golang.org/x/sys/windows"
	"golang.org/x/sys/windows/registry"
)

func stubKnownFolder(t *testing.T, id *windows.KNOWNFOLDERID, path string) {
	t.Helper()
	previous := lookupKnownFolder
	lookupKnownFolder = func(got *windows.KNOWNFOLDERID, flags uint32) (string, error) {
		if got == id {
			return path, nil
		}
		return previous(got, flags)
	}
	t.Cleanup(func() { lookupKnownFolder = previous })
}

func TestDefaultRoot(t *testing.T) {
	t.Setenv("ProgramFiles", `C:\Users\test\evil`)
	t.Setenv("LOCALAPPDATA", `C:\Users\test\evil`)
	stubKnownFolder(t, windows.FOLDERID_ProgramFiles, `C:\Program Files`)
	stubKnownFolder(t, windows.FOLDERID_LocalAppData, `C:\Users\test\AppData\Local`)
	root, err := DefaultRoot(false)
	if err != nil {
		t.Fatal(err)
	}
	if !strings.HasSuffix(strings.ToLower(root), `programs\chast`) {
		t.Fatalf("per-user root = %q", root)
	}
	machine, err := DefaultRoot(true)
	if err != nil {
		t.Fatal(err)
	}
	if !strings.HasSuffix(strings.ToLower(machine), `chast`) ||
		strings.Contains(strings.ToLower(machine), "programs") {
		t.Fatalf("machine root = %q", machine)
	}
}

func TestMachineInstallRootMustBeBelowProgramFiles(t *testing.T) {
	stubKnownFolder(t, windows.FOLDERID_ProgramFiles, `C:\Program Files`)
	if err := validateMachineInstallRoot(`C:\Program Files\chast`); err != nil {
		t.Fatalf("Program Files root rejected: %v", err)
	}
	for _, root := range []string{`C:\Program Files`, `C:\Users\test\chast`, `D:\Apps\chast`} {
		if err := validateMachineInstallRoot(root); err == nil ||
			!strings.Contains(err.Error(), "must be below") {
			t.Fatalf("machine root %q = %v", root, err)
		}
	}
}

func TestCheckElevation(t *testing.T) {
	if err := checkElevation(Options{Service: true}); err == nil {
		t.Fatal("--service without --machine was accepted")
	}
	err := checkElevation(Options{Machine: true})
	if (err == nil) != IsElevated() {
		t.Fatalf("machine check = %v, elevated = %v", err, IsElevated())
	}
	if err := checkElevation(Options{}); err != nil {
		t.Fatalf("per-user check: %v", err)
	}
}

func TestDefaultLogPathSeparatesMachineAndUserLogs(t *testing.T) {
	stubKnownFolder(t, windows.FOLDERID_ProgramData, `C:\ProgramData`)
	stubKnownFolder(t, windows.FOLDERID_LocalAppData, `C:\Users\test\AppData\Local`)

	machine, err := defaultLogPath(Options{Machine: true}, "install")
	if err != nil {
		t.Fatal(err)
	}
	if !strings.HasPrefix(machine, `C:\ProgramData\chast\logs\install-`) ||
		!strings.HasSuffix(machine, ".log") {
		t.Fatalf("machine log path = %q", machine)
	}
	user, err := defaultLogPath(Options{}, "uninstall")
	if err != nil {
		t.Fatal(err)
	}
	if !strings.HasPrefix(user, `C:\Users\test\AppData\Local\chast\logs\uninstall-`) ||
		!strings.HasSuffix(user, ".log") {
		t.Fatalf("user log path = %q", user)
	}
	if strings.EqualFold(machine, user) {
		t.Fatalf("machine and user logs share the same path %q", machine)
	}
}

func TestCheckInstalledVersionUsesNumericComparison(t *testing.T) {
	tests := []struct {
		name           string
		installed      string
		packageVersion string
		allowDowngrade bool
		wantErr        bool
	}{
		{name: "upgrade", installed: "1.2.3", packageVersion: "1.2.4"},
		{name: "same", installed: "1.2.3", packageVersion: "1.2.3"},
		{name: "same shorter", installed: "1.2.3", packageVersion: "1.2.3.0"},
		{name: "downgrade", installed: "1.2.3", packageVersion: "1.2.2", wantErr: true},
		{name: "downgrade explicitly allowed", installed: "1.2.3", packageVersion: "1.2.2", allowDowngrade: true},
		{name: "dev build skips", installed: "1.2.3", packageVersion: "dev"},
	}
	for _, test := range tests {
		t.Run(test.name, func(t *testing.T) {
			previous := probeInstalledVersion
			probeInstalledVersion = func(Options) (string, error) { return test.installed, nil }
			t.Cleanup(func() { probeInstalledVersion = previous })
			err := checkInstalledVersion(Options{
				Version:        test.packageVersion,
				AllowDowngrade: test.allowDowngrade,
			})
			if (err != nil) != test.wantErr {
				t.Fatalf("checkInstalledVersion = %v, want error %t", err, test.wantErr)
			}
			if err != nil && !strings.Contains(err.Error(), "--allow-downgrade") {
				t.Fatalf("downgrade error does not name the override: %v", err)
			}
		})
	}
}

func TestCheckRunningInstallProcessesScopesAndAllowsServices(t *testing.T) {
	root := filepath.Join(t.TempDir(), "chast")
	outside := filepath.Join(t.TempDir(), "portable")
	host := filepath.Join(root, "chast-host.exe")
	service := filepath.Join(root, "chast-service.exe")
	viewer := filepath.Join(root, "chast_viewer.exe")
	portable := filepath.Join(outside, "chast_viewer.exe")
	previous := probeProcesses
	probeProcesses = func() ([]string, error) {
		return []string{host, service, viewer, portable}, nil
	}
	t.Cleanup(func() { probeProcesses = previous })

	err := checkRunningInstallProcesses(root, true)
	if err == nil || !strings.Contains(err.Error(), viewer) || strings.Contains(err.Error(), host) {
		t.Fatalf("service-allowed process check = %v", err)
	}
	probeProcesses = func() ([]string, error) { return []string{host, service, portable}, nil }
	if err := checkRunningInstallProcesses(root, true); err != nil {
		t.Fatalf("registered service processes blocked the upgrade: %v", err)
	}
	probeProcesses = func() ([]string, error) { return []string{portable}, nil }
	if err := checkRunningInstallProcesses(root, false); err != nil {
		t.Fatalf("processes outside the install root blocked the upgrade: %v", err)
	}
	probeProcesses = func() ([]string, error) { return []string{viewer}, nil }
	if err := checkRunningInstallProcesses(root, false); err == nil ||
		!strings.Contains(err.Error(), viewer) {
		t.Fatalf("running viewer was not reported: %v", err)
	}
}

func TestCheckPendingRebootRejectsRecordedReasons(t *testing.T) {
	previous := probePendingReboot
	t.Cleanup(func() { probePendingReboot = previous })
	probePendingReboot = func() ([]string, error) {
		return []string{`SYSTEM\CurrentControlSet\Control\Session Manager\PendingFileRenameOperations`}, nil
	}
	err := checkPendingReboot()
	if err == nil || !strings.Contains(err.Error(), "pending restart") ||
		!strings.Contains(err.Error(), "PendingFileRenameOperations") {
		t.Fatalf("pending reboot error = %v", err)
	}
	probePendingReboot = func() ([]string, error) { return nil, nil }
	if err := checkPendingReboot(); err != nil {
		t.Fatalf("clear reboot state: %v", err)
	}
}

func TestCheckFreeSpaceReservesEnoughRoom(t *testing.T) {
	previous := probeFreeSpace
	t.Cleanup(func() { probeFreeSpace = previous })
	probeFreeSpace = func(_ *uint16, available, total, free *uint64) error {
		*available = minimumInstallFreeBytes - 1
		*total = 1 << 30
		*free = minimumInstallFreeBytes - 1
		return nil
	}
	root := filepath.Join(t.TempDir(), "chast")
	if err := checkFreeSpace(root); err == nil || !strings.Contains(err.Error(), "at least") {
		t.Fatalf("low disk error = %v", err)
	}
	probeFreeSpace = func(_ *uint16, available, total, free *uint64) error {
		*available = minimumInstallFreeBytes
		*total = 1 << 30
		*free = minimumInstallFreeBytes
		return nil
	}
	if err := checkFreeSpace(root); err != nil {
		t.Fatalf("enough disk space: %v", err)
	}
}

func TestCompareVersions(t *testing.T) {
	cases := []struct {
		left, right string
		want        int
		wantErr     bool
	}{
		{"1.2.3", "1.2.3", 0, false},
		{"v1.2.4", "1.2.3", 1, false},
		{"1.2", "1.2.0", 0, false},
		{"1.2.3.4", "1.2.3", 1, false},
		{"dev", "1.2.3", 0, true},
		{"1.2.x", "1.2.3", 0, true},
		{"1.2.3.4.5", "1.2.3", 0, true},
	}
	for _, test := range cases {
		got, err := compareVersions(test.left, test.right)
		if (err != nil) != test.wantErr {
			t.Errorf("compareVersions(%q, %q) error = %v", test.left, test.right, err)
			continue
		}
		if !test.wantErr && got != test.want {
			t.Errorf("compareVersions(%q, %q) = %d, want %d", test.left, test.right, got, test.want)
		}
	}
}

func TestStoppedServiceStillBlocksLeftoverProcesses(t *testing.T) {
	root := filepath.Join(t.TempDir(), "chast")
	previousStatus := serviceStatusProbe
	previousInstalled := serviceInstalledProbe
	previousCommand := serviceCommandProbe
	previousProcesses := probeProcesses
	previousStart := startServiceProbe
	t.Cleanup(func() {
		serviceStatusProbe = previousStatus
		serviceInstalledProbe = previousInstalled
		serviceCommandProbe = previousCommand
		probeProcesses = previousProcesses
		startServiceProbe = previousStart
	})
	serviceInstalledProbe = func() bool { return true }
	serviceCommandProbe = func() (string, error) { return quoteForCmd(filepath.Join(root, "chast-service.exe")) + " --run", nil }
	serviceStatusProbe = func() string { return "Stopped" }
	probeProcesses = func() ([]string, error) {
		return []string{filepath.Join(root, hostExe)}, nil
	}
	starts := 0
	startServiceProbe = func() (string, error) {
		starts++
		return "", nil
	}
	_, err := prepareInstall(Options{Machine: true, Root: root, AllowDowngrade: true})
	if err == nil || !strings.Contains(err.Error(), hostExe) {
		t.Fatalf("leftover stopped-service process error = %v", err)
	}
	if starts != 0 {
		t.Fatalf("an already stopped service was started %d times", starts)
	}
}

func TestStoppedServiceWithUnreadableStateFailsClosed(t *testing.T) {
	root := filepath.Join(t.TempDir(), "chast")
	previousStatus := serviceStatusProbe
	previousInstalled := serviceInstalledProbe
	previousCommand := serviceCommandProbe
	t.Cleanup(func() {
		serviceStatusProbe = previousStatus
		serviceInstalledProbe = previousInstalled
		serviceCommandProbe = previousCommand
	})
	serviceInstalledProbe = func() bool { return true }
	serviceCommandProbe = func() (string, error) { return quoteForCmd(filepath.Join(root, "chast-service.exe")) + " --run", nil }
	serviceStatusProbe = func() string { return "" }
	_, err := prepareInstall(Options{Machine: true, Root: root})
	if err == nil || !strings.Contains(err.Error(), "state could not be read") {
		t.Fatalf("unreadable service state = %v", err)
	}
}

func TestProtocolRegistrationRoundtrip(t *testing.T) {
	dir := t.TempDir()
	root := filepath.Join(dir, "chast")
	if err := os.MkdirAll(root, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(root, viewerExe), []byte("viewer"), 0o755); err != nil {
		t.Fatal(err)
	}
	opts := Options{
		Root:           root,
		AppID:          "chast-accept-unit",
		Protocol:       true,
		ProtocolScheme: "chast-accept-unit",
	}
	key, err := protocolKey(opts)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() {
		run("reg.exe", "delete", key, "/f")
	})
	if err := platformInstall(opts, 1); err != nil {
		t.Fatalf("platformInstall: %v", err)
	}
	query := func(args ...string) string {
		out, err := run("reg.exe", append([]string{"query", key}, args...)...)
		if err != nil {
			t.Fatalf("query %v: %v (%s)", args, err, out)
		}
		return out
	}
	if out := query("/ve"); !strings.Contains(out, "URL:chast Protocol") {
		t.Fatalf("default value: %s", out)
	}
	if out := query("/v", "URL Protocol"); !strings.Contains(out, "URL Protocol") {
		t.Fatalf("URL Protocol: %s", out)
	}
	if out := query("/v", "DefaultIcon"); !strings.Contains(out, viewerExe) || !strings.Contains(out, ",0") {
		t.Fatalf("DefaultIcon: %s", out)
	}
	command, err := run("reg.exe", "query", key+`\shell\open\command`, "/ve")
	if err != nil {
		t.Fatalf("query open command: %v (%s)", err, command)
	}
	if !strings.Contains(command, viewerExe) || !strings.Contains(command, `"%1"`) {
		t.Fatalf("open command: %s", command)
	}
	if out, err := run("reg.exe", "query", key, "/v", `shell\open\command`); err == nil {
		t.Fatalf("the open command was written as a value of the root key: %s", out)
	}
	if err := platformUninstall(opts); err != nil {
		t.Fatalf("platformUninstall: %v", err)
	}
	if _, err := run("reg.exe", "query", key); err == nil {
		t.Fatal("the URL scheme registration survived uninstall")
	}
}

func TestProtocolCommandQuotesPath(t *testing.T) {
	want := `"C:\Program Files\chast\chast_viewer.exe" "%1"`
	if got := protocolCommand(`C:\Program Files\chast`); got != want {
		t.Fatalf("protocolCommand = %q, want %q", got, want)
	}
}

func TestProtocolKey(t *testing.T) {
	key, err := protocolKey(Options{})
	if err != nil {
		t.Fatal(err)
	}
	if !strings.HasSuffix(key, `\Software\Classes\chast`) || !strings.HasPrefix(key, "HKCU") {
		t.Fatalf("per-user key = %q", key)
	}
	key, err = protocolKey(Options{Machine: true, ProtocolScheme: "chast-test"})
	if err != nil {
		t.Fatal(err)
	}
	if !strings.HasPrefix(key, "HKLM") || !strings.HasSuffix(key, `\Software\Classes\chast-test`) {
		t.Fatalf("machine key = %q", key)
	}
	for _, scheme := range []string{"1chast", "chast scheme", `chast\x`} {
		if _, err := protocolKey(Options{ProtocolScheme: scheme}); err == nil {
			t.Fatalf("scheme %q was accepted", scheme)
		}
	}
}

func TestVirtualDisplayOptions(t *testing.T) {
	if err := checkElevation(Options{VirtualDisplay: true, VirtualDisplayCount: 1}); err == nil ||
		!strings.Contains(err.Error(), "--machine") {
		t.Fatalf("--virtual-display without --machine = %v", err)
	}
	if err := checkElevation(Options{Machine: true, VirtualDisplay: true, VirtualDisplayCount: 5}); err == nil ||
		!strings.Contains(err.Error(), "1 to 4") {
		t.Fatalf("--virtual-display-count 5 = %v", err)
	}
	if err := checkElevation(Options{Machine: true, VirtualDisplay: true, VirtualDisplayCount: 0}); err == nil ||
		!strings.Contains(err.Error(), "1 to 4") {
		t.Fatalf("--virtual-display-count 0 = %v", err)
	}
}

func TestVirtualDisplayPaths(t *testing.T) {
	wantPackage := filepath.Join(`C:\chast`, "drivers", "usbmmidd_v2")
	if got := virtualDisplayPackageDir(`C:\chast`); got != wantPackage {
		t.Fatalf("package dir = %q, want %q", got, wantPackage)
	}
	stubKnownFolder(t, windows.FOLDERID_ProgramData, `C:\pd`)
	statePath, logPath, err := virtualDisplayPaths()
	if err != nil {
		t.Fatal(err)
	}
	if statePath != filepath.Join(`C:\pd`, "chast", "virtual-display.json") {
		t.Fatalf("state path = %q", statePath)
	}
	if logPath != filepath.Join(`C:\pd`, "chast", "vdisplay.log") {
		t.Fatalf("log path = %q", logPath)
	}
}

func TestInstallVirtualDisplayRefusesMissingPieces(t *testing.T) {
	root := t.TempDir()
	err := installVirtualDisplay(Options{Root: root, VirtualDisplayCount: 1})
	if err == nil || !strings.Contains(err.Error(), hostExe) {
		t.Fatalf("missing host error = %v", err)
	}
	if err := os.WriteFile(filepath.Join(root, hostExe), []byte("host"), 0o755); err != nil {
		t.Fatal(err)
	}
	err = installVirtualDisplay(Options{Root: root, VirtualDisplayCount: 1})
	if err == nil || !strings.Contains(err.Error(), "driver package") {
		t.Fatalf("missing package error = %v", err)
	}
}

func TestUninstallVirtualDisplaySkipsWithoutRecord(t *testing.T) {
	stubKnownFolder(t, windows.FOLDERID_ProgramData, t.TempDir())
	if err := uninstallVirtualDisplay(Options{Root: t.TempDir()}); err != nil {
		t.Fatalf("uninstall without a record: %v", err)
	}
}

func TestUninstallVirtualDisplayKeepsFilesWhenHostMissing(t *testing.T) {
	programData := t.TempDir()
	stubKnownFolder(t, windows.FOLDERID_ProgramData, programData)
	if err := os.MkdirAll(filepath.Join(programData, "chast"), 0o755); err != nil {
		t.Fatal(err)
	}
	statePath, _, err := virtualDisplayPaths()
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(statePath, []byte(`{"owned":true}`), 0o644); err != nil {
		t.Fatal(err)
	}
	root := t.TempDir()
	err = uninstallVirtualDisplay(Options{Root: root})
	if err == nil || !strings.Contains(err.Error(), hostExe) {
		t.Fatalf("missing host uninstall error = %v", err)
	}
	if _, statErr := os.Stat(root); statErr != nil {
		t.Fatalf("uninstall removed the tree before the driver: %v", statErr)
	}
}

func TestUninstallEntryAndShortcutRoundtrip(t *testing.T) {
	dir := t.TempDir()
	root := filepath.Join(dir, "chast")
	if err := os.MkdirAll(root, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(root, viewerExe), []byte("viewer"), 0o755); err != nil {
		t.Fatal(err)
	}
	stubKnownFolder(t, windows.FOLDERID_Programs, filepath.Join(dir, "programs"))
	opts := Options{Root: root, AppID: "chast-accept-unit", Version: "9.9.9", Shortcut: true, Register: true}
	key, err := uninstallKey(opts)
	if err != nil {
		t.Fatal(err)
	}
	shortcut, err := shortcutPath(opts)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() {
		run("reg.exe", "delete", key, "/f")
		os.Remove(shortcut)
	})
	if err := platformInstall(opts, 2048); err != nil {
		t.Fatalf("platformInstall: %v", err)
	}
	query := func(value string) string {
		out, err := run("reg.exe", "query", key, "/v", value)
		if err != nil {
			t.Fatalf("query %s: %v (%s)", value, err, out)
		}
		return out
	}
	if out := query("DisplayVersion"); !strings.Contains(out, "9.9.9") {
		t.Fatalf("DisplayVersion: %s", out)
	}
	if out := query("UninstallString"); !strings.Contains(out, "--uninstall") || !strings.Contains(out, root) {
		t.Fatalf("UninstallString: %s", out)
	}
	if out := query("QuietUninstallString"); !strings.Contains(out, "--quiet") {
		t.Fatalf("QuietUninstallString: %s", out)
	}
	registration, err := registry.OpenKey(registry.CURRENT_USER, key[5:], registry.READ)
	if err != nil {
		t.Fatal(err)
	}
	defer registration.Close()
	for _, value := range []string{"UninstallString", "QuietUninstallString"} {
		command, _, err := registration.GetStringValue(value)
		if err != nil {
			t.Fatal(err)
		}
		args, err := windows.DecomposeCommandLine(command)
		if err != nil {
			t.Fatal(err)
		}
		flags := flag.NewFlagSet("uninstall", flag.ContinueOnError)
		appID := flags.String("app-id", "chast", "")
		installRoot := flags.String("root", "", "")
		flags.Bool("uninstall", false, "")
		quiet := flags.Bool("quiet", false, "")
		if err := flags.Parse(args[1:]); err != nil || *appID != opts.AppID || *installRoot != root || *quiet != (value == "QuietUninstallString") {
			t.Fatalf("%s does not restore the original install options: %s, %v", value, command, err)
		}
	}
	if out := query("EstimatedSize"); !strings.Contains(out, "0x2") {
		t.Fatalf("EstimatedSize: %s", out)
	}
	if out := query("DisplayIcon"); !strings.Contains(out, viewerExe) {
		t.Fatalf("DisplayIcon: %s", out)
	}
	if _, err := os.Stat(shortcut); err != nil {
		t.Fatalf("shortcut missing: %v", err)
	}
	if err := platformUninstall(opts); err != nil {
		t.Fatalf("platformUninstall: %v", err)
	}
	if _, err := run("reg.exe", "query", key); err == nil {
		t.Fatal("the uninstall entry survived")
	}
	if _, err := os.Stat(shortcut); !os.IsNotExist(err) {
		t.Fatalf("shortcut survived: %v", err)
	}
}
