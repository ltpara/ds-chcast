//go:build windows

package setup

import (
	"encoding/base64"
	"errors"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
	"syscall"
	"time"
	"unicode/utf16"
	"unsafe"

	"golang.org/x/sys/windows"
	"golang.org/x/sys/windows/registry"
	"golang.org/x/sys/windows/svc/mgr"
)

const (
	viewerExe = "chast_viewer.exe"
	hostExe   = "chast-host.exe"
)

var (
	advapi32                = syscall.NewLazyDLL("advapi32.dll")
	procGetTokenInformation = advapi32.NewProc("GetTokenInformation")
	lookupKnownFolder       = windows.KnownFolderPath
	// Probes are seams for tests. Production code calls the Windows APIs.
	probeFreeSpace        = windows.GetDiskFreeSpaceEx
	probeProcesses        = runningExecutables
	probePendingReboot    = pendingRebootReasons
	probeInstalledVersion = installedDisplayVersion
	probeElevation        = IsElevated
	probeMachineRoot      = validateMachineInstallRoot
	probeVdisplayCommand  = run
	// serviceStatusProbe and serviceInstalledProbe keep the service lifecycle
	// unit-testable without touching SCM.
	serviceStatusProbe    = serviceStatus
	serviceInstalledProbe = serviceInstalled
	serviceCommandProbe   = serviceCommand
	startServiceProbe     = func() (string, error) {
		return runPowerShell("Start-Service -Name 'chast-host' -ErrorAction Stop")
	}
)

// DefaultRoot returns the per-user or machine-wide install directory.
func DefaultRoot(machine bool) (string, error) {
	if machine {
		base, err := knownFolder(windows.FOLDERID_ProgramFiles, "Program Files")
		if err != nil {
			return "", err
		}
		return filepath.Join(base, "chast"), nil
	}
	base, err := knownFolder(windows.FOLDERID_LocalAppData, "LocalAppData")
	if err != nil {
		return "", err
	}
	return filepath.Join(base, "Programs", "chast"), nil
}

func knownFolder(id *windows.KNOWNFOLDERID, label string) (string, error) {
	path, err := lookupKnownFolder(id, windows.KF_FLAG_DEFAULT)
	if err != nil {
		return "", fmt.Errorf("resolve %s: %w", label, err)
	}
	if strings.TrimSpace(path) == "" {
		return "", fmt.Errorf("resolve %s: the known folder is empty", label)
	}
	return filepath.Clean(path), nil
}

// IsElevated reports whether the current process holds an elevated token.
func IsElevated() bool {
	process, err := syscall.GetCurrentProcess()
	if err != nil {
		return false
	}
	var token syscall.Token
	if err := syscall.OpenProcessToken(process, syscall.TOKEN_QUERY, &token); err != nil {
		return false
	}
	defer token.Close()
	var elevated uint32
	var size uint32
	const tokenElevation = 20
	r, _, _ := procGetTokenInformation.Call(uintptr(token), tokenElevation,
		uintptr(unsafe.Pointer(&elevated)), unsafe.Sizeof(elevated), uintptr(unsafe.Pointer(&size)))
	return r != 0 && elevated != 0
}

// prepareInstall stops a registered chast-host service so its executable can
// be replaced. The returned function starts it again and waits until the new
// binary is running, so the installer can roll back when it does not.
func prepareInstall(opts Options) (func() error, error) {
	if !opts.Machine || !serviceInstalledProbe() {
		return nil, nil
	}
	if err := checkServiceOwnership(opts.Root); err != nil {
		return nil, err
	}
	start := func() error {
		if serviceStatusProbe() == "Running" {
			return nil
		}
		if out, err := startServiceProbe(); err != nil {
			return fmt.Errorf("start the chast-host service: %w (%s)", err, firstLine(out))
		}
		for i := 0; i < 30; i++ {
			if serviceStatusProbe() == "Running" {
				return nil
			}
			time.Sleep(500 * time.Millisecond)
		}
		return errors.New("the chast-host service did not reach the running state")
	}
	checkStopped := func(restart bool) error {
		if err := checkRunningInstallProcesses(opts.Root, false); err != nil {
			err = fmt.Errorf("the install path is still in use after stopping chast-host: %w", err)
			if restart {
				if startErr := start(); startErr != nil {
					return fmt.Errorf("%v (restarting the chast-host service also failed: %v)", err, startErr)
				}
			}
			return err
		}
		return nil
	}
	status := serviceStatusProbe()
	if status == "Stopped" || status == "" {
		if status == "" {
			return nil, errors.New("the chast-host service is installed but its state could not be read; check the service and retry")
		}
		if err := checkStopped(false); err != nil {
			return nil, err
		}
		return nil, nil
	}
	opts.logf("stopping the chast-host service")
	if out, err := runPowerShell("Stop-Service -Name 'chast-host' -Force -ErrorAction Stop"); err != nil {
		return nil, fmt.Errorf("stop the chast-host service: %w (%s)", err, firstLine(out))
	}
	for i := 0; i < 30; i++ {
		if serviceStatusProbe() == "Stopped" {
			if err := checkStopped(true); err != nil {
				return nil, err
			}
			return start, nil
		}
		time.Sleep(500 * time.Millisecond)
	}
	return nil, errors.New("the chast-host service did not stop; stop it and rerun the installer")
}

func serviceStatus() string {
	out, err := runPowerShell("$s = Get-Service -Name 'chast-host' -ErrorAction SilentlyContinue; if ($s) { $s.Status.ToString() }")
	if err != nil {
		return ""
	}
	return firstLine(out)
}

func platformInstall(opts Options, payloadBytes int64) error {
	if err := checkElevation(opts); err != nil {
		return err
	}
	if opts.Register {
		if err := writeUninstallEntry(opts, payloadBytes); err != nil {
			return err
		}
		opts.logf("registered %s in Programs and Features", opts.AppID)
	}
	if opts.Shortcut {
		if err := createShortcut(opts); err != nil {
			return err
		}
		opts.logf("created the Start Menu shortcut")
	}
	if opts.Protocol {
		if err := registerProtocol(opts); err != nil {
			return err
		}
		opts.logf("registered the chast:// URL scheme")
	}
	if opts.Service {
		service := filepath.Join(opts.Root, "chast-service.exe")
		if _, err := os.Stat(service); err != nil {
			return fmt.Errorf("--service needs %s in the payload: %w", filepath.Base(service), err)
		}
		opts.logf("registering the chast-host service")
		if out, err := run(service, "--install"); err != nil {
			return fmt.Errorf("chast-service --install: %w (%s)", err, firstLine(out))
		}
		opts.logf("chast-host service installed")
	}
	return nil
}

func platformUninstall(opts Options) error {
	if err := checkElevation(opts); err != nil {
		return err
	}
	if opts.Machine && serviceInstalledProbe() {
		if err := checkServiceOwnership(opts.Root); err != nil {
			return err
		}
		service := filepath.Join(opts.Root, "chast-service.exe")
		if _, err := os.Stat(service); err != nil {
			return fmt.Errorf("service uninstall needs %s: %w", service, err)
		}
		opts.logf("removing the chast-host service")
		if out, err := run(service, "--uninstall"); err != nil {
			return fmt.Errorf("chast-service --uninstall: %w (%s)", err, firstLine(out))
		}
	}
	// Remove the driver before deleting the tree: --vdisplay uninstall lives
	// in chast-host.exe, and a failure must keep the installed files so the
	// operator can retry instead of leaving an orphaned driver behind. The
	// driver is machine-wide, so only a machine uninstall may touch it.
	if opts.Machine {
		if err := uninstallVirtualDisplay(opts); err != nil {
			return err
		}
	}
	removeShortcut(opts)
	if err := removeProtocol(opts); err != nil {
		return err
	}
	key, err := uninstallKey(opts)
	if err != nil {
		return err
	}
	if out, err := run("reg.exe", "query", key); err != nil {
		_ = out
		return nil
	}
	if out, err := run("reg.exe", "delete", key, "/f"); err != nil {
		return fmt.Errorf("remove the uninstall entry: %w (%s)", err, firstLine(out))
	}
	return nil
}

// finishUninstall removes the tree. When the uninstaller itself runs from the
// install root Windows keeps its image locked, so everything else is deleted
// now and a detached PowerShell retries the rest after this process exits.
func finishUninstall(root string, lock *installLock) error {
	root, err := safeRoot(root)
	if err != nil {
		return err
	}
	self, selfErr := os.Executable()
	if selfErr != nil || !inside(self, root) {
		return RemoveTree(root)
	}
	if err := pruneTree(root, self); err != nil {
		return fmt.Errorf("remove %s: %w", root, err)
	}
	script := fmt.Sprintf(
		"Start-Sleep -Seconds 2\n"+
			"for ($i = 0; $i -lt 20; $i++) {\n"+
			"  try { Remove-Item -LiteralPath '%s' -Recurse -Force -ErrorAction Stop; break }\n"+
			"  catch { Start-Sleep -Milliseconds 500 }\n"+
			"}\n", psQuote(root))
	cmd := exec.Command("powershell.exe", "-NoProfile", "-NonInteractive",
		"-EncodedCommand", encodePowerShell(script))
	// DETACHED_PROCESS makes PowerShell exit without running the script, so
	// detach with CREATE_NO_WINDOW and its own process group instead.
	cmd.SysProcAttr = &syscall.SysProcAttr{HideWindow: true, CreationFlags: 0x08000000 | 0x00000200}
	if err := lock.startCleanup(cmd); err != nil {
		return fmt.Errorf("schedule the removal of %s: %w", root, err)
	}
	return cmd.Process.Release()
}

func checkElevation(opts Options) error {
	if opts.Service && !opts.Machine {
		return errors.New("--service requires --machine")
	}
	if opts.VirtualDisplay {
		if !opts.Machine {
			return errors.New("--virtual-display requires --machine")
		}
		if opts.VirtualDisplayCount < 1 || opts.VirtualDisplayCount > 4 {
			return errors.New("--virtual-display-count must be from 1 to 4")
		}
	}
	if opts.Machine && !probeElevation() {
		return errors.New("installing for all users requires an elevated prompt")
	}
	return nil
}

func preflightInstall(opts Options) error {
	if err := checkElevation(opts); err != nil {
		return err
	}
	if opts.Machine {
		if err := probeMachineRoot(opts.Root); err != nil {
			return err
		}
	}
	if err := checkFreeSpace(opts.Root); err != nil {
		return err
	}
	allowServiceProcesses := opts.Machine && serviceInstalledProbe()
	if allowServiceProcesses {
		if err := checkServiceOwnership(opts.Root); err != nil {
			return err
		}
	}
	if err := checkRunningInstallProcesses(opts.Root, allowServiceProcesses); err != nil {
		return err
	}
	if opts.Machine {
		if err := checkServiceStartState(); err != nil {
			return err
		}
	}
	if err := checkPendingReboot(); err != nil {
		return err
	}
	if err := checkInstalledVersion(opts); err != nil {
		return err
	}
	return nil
}

func preflightUninstall(opts Options) error {
	if err := checkElevation(opts); err != nil {
		return err
	}
	if opts.Machine {
		if err := probeMachineRoot(opts.Root); err != nil {
			return err
		}
		if serviceInstalledProbe() {
			if err := checkServiceOwnership(opts.Root); err != nil {
				return err
			}
		}
		if err := checkServiceStartState(); err != nil {
			return err
		}
	}
	self, err := os.Executable()
	if err != nil {
		return fmt.Errorf("locate the uninstaller: %w", err)
	}
	if !inside(self, opts.Root) {
		return fmt.Errorf("run the installed uninstaller from inside %s", opts.Root)
	}
	return nil
}

const minimumInstallFreeBytes = 256 << 20

// checkFreeSpace runs before any file or service change. The payload size is
// not known here, so reserve enough for the extracted tree, the staged
// entries and the installer copy without pretending to be exact.
func checkFreeSpace(root string) error {
	probe := root
	for {
		info, err := os.Stat(probe)
		if err == nil {
			if !info.IsDir() {
				probe = filepath.Dir(probe)
				continue
			}
			break
		}
		if !os.IsNotExist(err) {
			return fmt.Errorf("inspect install path %s for free space: %w", probe, err)
		}
		parent := filepath.Dir(probe)
		if parent == probe {
			return fmt.Errorf("resolve a parent of install path %s for free space", root)
		}
		probe = parent
	}
	directory, err := syscall.UTF16PtrFromString(probe)
	if err != nil {
		return fmt.Errorf("resolve install path %s: %w", probe, err)
	}
	var available, total, free uint64
	if err := probeFreeSpace(directory, &available, &total, &free); err != nil {
		return fmt.Errorf("read free space for %s: %w", probe, err)
	}
	if available < minimumInstallFreeBytes {
		return fmt.Errorf("install path %s has %d bytes free; at least %d bytes are required",
			probe, available, uint64(minimumInstallFreeBytes))
	}
	return nil
}

var installProcessNames = []string{
	"chast-host.exe",
	"chast-service.exe",
	"chast-setup.exe",
	"chast_viewer.exe",
	"chast-tunnel.exe",
}

// checkRunningInstallProcesses reports only processes whose executable is
// inside this install root. A portable copy elsewhere must not block an
// installed upgrade.
func checkRunningInstallProcesses(root string, allowServiceProcesses bool) error {
	executables, err := probeProcesses()
	if err != nil {
		return fmt.Errorf("inspect running install programs: %w", err)
	}
	self, _ := os.Executable()
	var blockers []string
	for _, executable := range executables {
		if samePath(executable, self) || !inside(executable, root) {
			continue
		}
		base := strings.ToLower(filepath.Base(executable))
		if allowServiceProcesses && (base == hostExe || base == "chast-service.exe") {
			continue
		}
		for _, name := range installProcessNames {
			if base == name {
				blockers = append(blockers, executable)
				break
			}
		}
	}
	if len(blockers) == 0 {
		return nil
	}
	sort.Strings(blockers)
	return fmt.Errorf("the install path is in use; close the running programs first: %s",
		strings.Join(blockers, ", "))
}

func runningExecutables() ([]string, error) {
	snapshot, err := windows.CreateToolhelp32Snapshot(windows.TH32CS_SNAPPROCESS, 0)
	if err != nil {
		return nil, err
	}
	defer windows.CloseHandle(snapshot)
	var entry windows.ProcessEntry32
	entry.Size = uint32(unsafe.Sizeof(entry))
	if err := windows.Process32First(snapshot, &entry); err != nil {
		return nil, err
	}
	var paths []string
	for {
		process, err := windows.OpenProcess(windows.PROCESS_QUERY_LIMITED_INFORMATION, false, entry.ProcessID)
		if err == nil {
			buffer := make([]uint16, windows.MAX_LONG_PATH)
			size := uint32(len(buffer))
			if err := windows.QueryFullProcessImageName(process, 0, &buffer[0], &size); err == nil {
				paths = append(paths, windows.UTF16ToString(buffer[:size]))
			}
			windows.CloseHandle(process)
		}
		err = windows.Process32Next(snapshot, &entry)
		if errors.Is(err, windows.ERROR_NO_MORE_FILES) {
			break
		}
		if err != nil {
			return nil, err
		}
	}
	return paths, nil
}

func pendingRebootReasons() ([]string, error) {
	var reasons []string
	for _, probe := range []struct {
		path  string
		value string
	}{
		{`SYSTEM\CurrentControlSet\Control\Session Manager`, "PendingFileRenameOperations"},
		{`SOFTWARE\Microsoft\Windows\CurrentVersion\Component Based Servicing\RebootPending`, ""},
		{`SOFTWARE\Microsoft\Windows\CurrentVersion\WindowsUpdate\Auto Update\RebootRequired`, ""},
	} {
		key, err := registry.OpenKey(registry.LOCAL_MACHINE, probe.path, registry.READ|registry.WOW64_64KEY)
		if errors.Is(err, syscall.ERROR_FILE_NOT_FOUND) || errors.Is(err, syscall.ERROR_PATH_NOT_FOUND) {
			continue
		}
		if err != nil {
			return nil, fmt.Errorf("inspect pending reboot state %s: %w", probe.path, err)
		}
		if probe.value == "" {
			reasons = append(reasons, probe.path)
			key.Close()
			continue
		}
		values, _, valueErr := key.GetStringsValue(probe.value)
		key.Close()
		if errors.Is(valueErr, syscall.ERROR_FILE_NOT_FOUND) {
			continue
		}
		if valueErr != nil {
			return nil, fmt.Errorf("inspect %s\\%s: %w", probe.path, probe.value, valueErr)
		}
		if len(values) != 0 {
			reasons = append(reasons, probe.path+`\`+probe.value)
		}
	}
	return reasons, nil
}

func checkPendingReboot() error {
	reasons, err := probePendingReboot()
	if err != nil {
		return err
	}
	if len(reasons) == 0 {
		return nil
	}
	return fmt.Errorf("Windows has a pending restart (%s); restart before upgrading",
		strings.Join(reasons, ", "))
}

func checkServiceStartState() error {
	status := serviceStatus()
	if status == "" {
		return nil
	}
	start := serviceStartType()
	if start == "" {
		return nil
	}
	switch strings.ToLower(start) {
	case "auto", "manual", "automatic", "boot", "system":
		return nil
	default:
		return fmt.Errorf("the chast-host service is %s and is disabled; enable it before upgrading", start)
	}
}

func serviceStartType() string {
	out, err := runPowerShell("$s = Get-CimInstance Win32_Service -Filter \"Name='chast-host'\" -ErrorAction SilentlyContinue; if ($s) { $s.StartMode.ToString() }")
	if err != nil {
		return ""
	}
	return firstLine(out)
}

func installedDisplayVersion(opts Options) (string, error) {
	appID := strings.TrimSpace(opts.AppID)
	if appID == "" {
		// No Programs and Features entry is being managed, so there is no
		// installed version to compare against (development/portable install).
		return "", nil
	}
	if strings.ContainsAny(appID, `\/`) {
		return "", fmt.Errorf("invalid application id %q", appID)
	}
	hive := registry.CURRENT_USER
	if opts.Machine {
		hive = registry.LOCAL_MACHINE
	}
	key, err := registry.OpenKey(hive,
		`Software\Microsoft\Windows\CurrentVersion\Uninstall\`+appID,
		registry.READ)
	if errors.Is(err, syscall.ERROR_FILE_NOT_FOUND) || errors.Is(err, syscall.ERROR_PATH_NOT_FOUND) {
		return "", nil
	}
	if err != nil {
		return "", fmt.Errorf("read the installed version: %w", err)
	}
	defer key.Close()
	version, _, err := key.GetStringValue("DisplayVersion")
	if errors.Is(err, syscall.ERROR_FILE_NOT_FOUND) {
		return "", nil
	}
	if err != nil {
		return "", fmt.Errorf("read the installed version: %w", err)
	}
	return strings.TrimSpace(version), nil
}

func checkInstalledVersion(opts Options) error {
	current, err := probeInstalledVersion(opts)
	if err != nil {
		return err
	}
	if current == "" || strings.TrimSpace(opts.Version) == "" {
		return nil
	}
	comparison, err := compareVersions(opts.Version, current)
	if err != nil {
		opts.logf("skipping downgrade protection: cannot compare installed version %q with package version %q: %v",
			current, opts.Version, err)
		return nil
	}
	if comparison < 0 && !opts.AllowDowngrade {
		return fmt.Errorf("installed version %s is newer than the package version %s; "+
			"use --allow-downgrade only after reviewing the rollback plan",
			current, opts.Version)
	}
	return nil
}

func compareVersions(a, b string) (int, error) {
	split := func(version string) ([]int, error) {
		parts := strings.Split(strings.TrimPrefix(version, "v"), ".")
		if len(parts) < 1 || len(parts) > 4 {
			return nil, errors.New("version must have one to four numeric components")
		}
		numbers := make([]int, 0, len(parts))
		for _, part := range parts {
			if part == "" {
				return nil, errors.New("empty version component")
			}
			number, err := strconv.Atoi(part)
			if err != nil || number < 0 {
				return nil, fmt.Errorf("non-numeric version component %q", part)
			}
			numbers = append(numbers, number)
		}
		return numbers, nil
	}
	left, err := split(a)
	if err != nil {
		return 0, err
	}
	right, err := split(b)
	if err != nil {
		return 0, err
	}
	for len(left) < len(right) {
		left = append(left, 0)
	}
	for len(right) < len(left) {
		right = append(right, 0)
	}
	for i := range left {
		switch {
		case left[i] < right[i]:
			return -1, nil
		case left[i] > right[i]:
			return 1, nil
		}
	}
	return 0, nil
}

func defaultLogPath(opts Options, operation string) (string, error) {
	var (
		base string
		err  error
	)
	if opts.Machine {
		base, err = knownFolder(windows.FOLDERID_ProgramData, "ProgramData")
	} else {
		base, err = knownFolder(windows.FOLDERID_LocalAppData, "LocalAppData")
	}
	if err != nil {
		return "", err
	}
	return filepath.Join(base, "chast", "logs", logFileName(operation)), nil
}

const trustedInstallerSID = "S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464"

func pathWithin(path, root string) bool {
	path = strings.ToLower(filepath.Clean(path))
	root = strings.ToLower(filepath.Clean(root))
	return path != root && strings.HasPrefix(path, root+string(filepath.Separator))
}

func trustedWriterSID(sid *windows.SID) bool {
	if sid == nil {
		return false
	}
	return sid.IsWellKnown(windows.WinLocalSystemSid) ||
		sid.IsWellKnown(windows.WinBuiltinAdministratorsSid) ||
		sid.String() == trustedInstallerSID
}

func trustedWriterACL(path string) error {
	descriptor, err := windows.GetNamedSecurityInfo(path, windows.SE_FILE_OBJECT,
		windows.OWNER_SECURITY_INFORMATION|windows.DACL_SECURITY_INFORMATION)
	if err != nil {
		return fmt.Errorf("read the install path security descriptor for %s: %w", path, err)
	}
	if descriptor == nil {
		return fmt.Errorf("install path %s has no security descriptor", path)
	}
	owner, _, err := descriptor.Owner()
	if err != nil {
		return fmt.Errorf("read the owner of %s: %w", path, err)
	}
	if !trustedWriterSID(owner) {
		return fmt.Errorf("install path %s is not owned by SYSTEM, Administrators, or TrustedInstaller", path)
	}
	acl, _, err := descriptor.DACL()
	if err != nil || acl == nil {
		if err == nil {
			err = errors.New("the DACL is missing or empty")
		}
		return fmt.Errorf("read the DACL of %s: %w", path, err)
	}
	const (
		writeMask = uint32(windows.FILE_WRITE_DATA | windows.FILE_APPEND_DATA |
			windows.FILE_WRITE_EA | windows.FILE_WRITE_ATTRIBUTES |
			0x00000040 | // FILE_DELETE_CHILD
			windows.DELETE | windows.WRITE_DAC | windows.WRITE_OWNER |
			windows.GENERIC_WRITE | windows.GENERIC_ALL)
		accessAllowedAceType = 0
	)
	for index := uint16(0); index < acl.AceCount; index++ {
		var ace *windows.ACCESS_ALLOWED_ACE
		if err := windows.GetAce(acl, uint32(index), &ace); err != nil {
			return fmt.Errorf("read ACE %d of %s: %w", index, path, err)
		}
		if ace == nil || ace.Header.AceFlags&windows.INHERIT_ONLY_ACE != 0 {
			continue
		}
		if uint32(ace.Mask)&writeMask == 0 {
			continue
		}
		if ace.Header.AceType != accessAllowedAceType {
			return fmt.Errorf("install path %s has an unsupported write ACE type %d", path, ace.Header.AceType)
		}
		sid := (*windows.SID)(unsafe.Pointer(&ace.SidStart))
		if !trustedWriterSID(sid) {
			return fmt.Errorf("install path %s grants write access to %s", path, sid.String())
		}
	}
	return nil
}

func validateMachineInstallRoot(root string) error {
	programFiles, err := knownFolder(windows.FOLDERID_ProgramFiles, "Program Files")
	if err != nil {
		return err
	}
	if !pathWithin(root, programFiles) {
		return fmt.Errorf("machine-wide install root %s must be below %s", root, programFiles)
	}
	relative, err := filepath.Rel(programFiles, root)
	if err != nil || relative == "." || relative == ".." ||
		strings.HasPrefix(relative, ".."+string(filepath.Separator)) {
		return fmt.Errorf("machine-wide install root %s must be below %s", root, programFiles)
	}
	current := programFiles
	components := append([]string{""}, strings.Split(relative, string(filepath.Separator))...)
	for _, component := range components {
		if component != "" {
			current = filepath.Join(current, component)
		}
		attributes, err := syscall.GetFileAttributes(syscall.StringToUTF16Ptr(current))
		if err != nil {
			if errors.Is(err, syscall.ERROR_FILE_NOT_FOUND) ||
				errors.Is(err, syscall.ERROR_PATH_NOT_FOUND) {
				continue
			}
			return fmt.Errorf("inspect machine-wide install path %s: %w", current, err)
		}
		if attributes&syscall.FILE_ATTRIBUTE_REPARSE_POINT != 0 {
			return fmt.Errorf("machine-wide install path %s is a reparse point", current)
		}
		if attributes&syscall.FILE_ATTRIBUTE_DIRECTORY == 0 {
			return fmt.Errorf("machine-wide install path %s is not a directory", current)
		}
		if err := trustedWriterACL(current); err != nil {
			return err
		}
	}
	return nil
}

// virtualDisplayPackageDir is where the payload carries the fixed-hash
// usbmmidd package. The installer never downloads a driver itself.
func virtualDisplayPackageDir(root string) string {
	return filepath.Join(root, "drivers", "usbmmidd_v2")
}

func virtualDisplayPaths() (string, string, error) {
	programData, err := knownFolder(windows.FOLDERID_ProgramData, "ProgramData")
	if err != nil {
		return "", "", err
	}
	root := filepath.Join(programData, "chast")
	return filepath.Join(root, "virtual-display.json"),
		filepath.Join(root, "vdisplay.log"), nil
}

func installVirtualDisplay(opts Options) error {
	opts.VirtualDisplay = true
	command, err := preparePlatformFinalization(opts)
	if err != nil {
		return err
	}
	if command == nil {
		return nil
	}
	return command()
}

// Validate the bundled inputs before platform registration or service changes.
// The returned command is run only after all reversible install steps succeed.
func preparePlatformFinalization(opts Options) (func() error, error) {
	if !opts.VirtualDisplay {
		return nil, nil
	}
	host := filepath.Join(opts.Root, hostExe)
	if _, err := os.Stat(host); err != nil {
		return nil, fmt.Errorf("--virtual-display needs %s in the payload: %w", hostExe, err)
	}
	packageDir := virtualDisplayPackageDir(opts.Root)
	if info, err := os.Stat(packageDir); err != nil || !info.IsDir() {
		return nil, fmt.Errorf("--virtual-display needs the driver package at %s (package it with -VirtualDisplayPackageDir)", packageDir)
	}
	_, logPath, err := virtualDisplayPaths()
	if err != nil {
		return nil, err
	}
	return func() error {
		out, err := probeVdisplayCommand(host, "--vdisplay", "install", "--package", packageDir,
			"--count", strconv.Itoa(opts.VirtualDisplayCount))
		if err != nil {
			return fmt.Errorf("virtual display install failed: %w (%s); inspect %s --vdisplay status and see %s", err,
				firstLine(out), quoteForCmd(host), logPath)
		}
		opts.logf("virtual display driver installed")
		return nil
	}, nil
}

func uninstallVirtualDisplay(opts Options) error {
	statePath, logPath, err := virtualDisplayPaths()
	if err != nil {
		return err
	}
	if _, err := os.Stat(statePath); err != nil {
		// No chast-owned record: either the driver was never installed or a
		// third party owns it, and --vdisplay uninstall would leave it alone.
		return nil
	}
	host := filepath.Join(opts.Root, hostExe)
	if _, err := os.Stat(host); err != nil {
		return fmt.Errorf("the virtual display driver is installed but %s is missing; "+
			"run %s --vdisplay uninstall before removing the install directory: %w",
			hostExe, host, err)
	}
	out, err := run(host, "--vdisplay", "uninstall")
	if err != nil {
		return fmt.Errorf("virtual display uninstall failed: %w (%s); see %s. "+
			"the installed files were kept", err, firstLine(out), logPath)
	}
	return nil
}

func uninstallKey(opts Options) (string, error) {
	appID := strings.TrimSpace(opts.AppID)
	if appID == "" || strings.ContainsAny(appID, `\/`) {
		return "", fmt.Errorf("invalid application id %q", appID)
	}
	hive := "HKCU"
	if opts.Machine {
		hive = "HKLM"
	}
	return hive + `\Software\Microsoft\Windows\CurrentVersion\Uninstall\` + appID, nil
}

// protocolKey points at the per-user or machine-wide URL scheme entry.
// ProtocolScheme is a test seam; installations always use "chast".
func protocolKey(opts Options) (string, error) {
	scheme := strings.TrimSpace(opts.ProtocolScheme)
	if scheme == "" {
		scheme = "chast"
	}
	if !validScheme(scheme) {
		return "", fmt.Errorf("invalid URL scheme %q", scheme)
	}
	hive := "HKCU"
	if opts.Machine {
		hive = "HKLM"
	}
	return hive + `\Software\Classes\` + scheme, nil
}

func validScheme(scheme string) bool {
	for i, c := range scheme {
		switch {
		case c >= 'a' && c <= 'z', c >= 'A' && c <= 'Z':
		case i > 0 && (c >= '0' && c <= '9' || c == '+' || c == '-' || c == '.'):
		default:
			return false
		}
	}
	return scheme != ""
}

// protocolCommand keeps the target quoted so an install path with spaces
// still resolves, and leaves %1 for the shell to substitute.
func protocolCommand(root string) string {
	return fmt.Sprintf("%s %s", quoteForCmd(filepath.Join(root, viewerExe)), quoteForCmd("%1"))
}

func registerProtocol(opts Options) error {
	key, err := protocolKey(opts)
	if err != nil {
		return err
	}
	target := filepath.Join(opts.Root, viewerExe)
	if _, err := os.Stat(target); err != nil {
		return fmt.Errorf("register the URL scheme: %w", err)
	}
	values := []struct{ name, data string }{
		{"", "URL:chast Protocol"},
		{"URL Protocol", ""},
		{"DefaultIcon", target + ",0"},
	}
	for _, value := range values {
		args := []string{"add", key}
		if value.name == "" {
			args = append(args, "/ve")
		} else {
			args = append(args, "/v", value.name)
		}
		args = append(args, "/t", "REG_SZ", "/d", value.data, "/f")
		if out, err := run("reg.exe", args...); err != nil {
			return fmt.Errorf("register the URL scheme: %w (%s)", err, firstLine(out))
		}
	}
	commandKey := key + `\shell\open\command`
	if out, err := run("reg.exe", "add", commandKey, "/ve", "/t", "REG_SZ", "/d",
		protocolCommand(opts.Root), "/f"); err != nil {
		return fmt.Errorf("register the URL scheme: %w (%s)", err, firstLine(out))
	}
	return nil
}

func removeProtocol(opts Options) error {
	key, err := protocolKey(opts)
	if err != nil {
		return err
	}
	if _, err := run("reg.exe", "query", key); err != nil {
		return nil
	}
	if out, err := run("reg.exe", "delete", key, "/f"); err != nil {
		return fmt.Errorf("remove the URL scheme: %w (%s)", err, firstLine(out))
	}
	return nil
}

func writeUninstallEntry(opts Options, payloadBytes int64) error {
	key, err := uninstallKey(opts)
	if err != nil {
		return err
	}
	root := opts.Root
	target := filepath.Join(root, viewerExe)
	uninstall := fmt.Sprintf("%s --uninstall --root \"%s\"", quoteForCmd(filepath.Join(root, "chast-setup.exe")), root)
	uninstall += " --app-id " + windows.EscapeArg(opts.AppID)
	if opts.Machine {
		uninstall += " --machine"
	}
	quiet := uninstall + " --quiet"
	size := payloadBytes / 1024
	if size < 1 {
		size = 1
	}
	values := []struct{ name, kind, data string }{
		{"DisplayName", "REG_SZ", "chast"},
		{"DisplayVersion", "REG_SZ", opts.Version},
		{"Publisher", "REG_SZ", "chast"},
		{"DisplayIcon", "REG_SZ", target},
		{"InstallLocation", "REG_SZ", root},
		{"UninstallString", "REG_SZ", uninstall},
		{"QuietUninstallString", "REG_SZ", quiet},
		{"NoModify", "REG_DWORD", "1"},
		{"NoRepair", "REG_DWORD", "1"},
		{"EstimatedSize", "REG_DWORD", strconv.FormatInt(size, 10)},
	}
	for _, value := range values {
		if out, err := run("reg.exe", "add", key, "/v", value.name, "/t", value.kind, "/d", value.data, "/f"); err != nil {
			return fmt.Errorf("write %s: %w (%s)", value.name, err, firstLine(out))
		}
	}
	return nil
}

func startMenuDir(machine bool) (string, error) {
	if machine {
		return knownFolder(windows.FOLDERID_CommonPrograms, "Common Programs")
	}
	return knownFolder(windows.FOLDERID_Programs, "Programs")
}

func shortcutPath(opts Options) (string, error) {
	dir, err := startMenuDir(opts.Machine)
	if err != nil {
		return "", err
	}
	return filepath.Join(dir, "chast.lnk"), nil
}

func createShortcut(opts Options) error {
	dir, err := startMenuDir(opts.Machine)
	if err != nil {
		return err
	}
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return fmt.Errorf("create the Start Menu directory: %w", err)
	}
	lnk, err := shortcutPath(opts)
	if err != nil {
		return err
	}
	target := filepath.Join(opts.Root, viewerExe)
	if _, err := os.Stat(target); err != nil {
		return fmt.Errorf("create the shortcut: %w", err)
	}
	script := fmt.Sprintf(
		"$shell = New-Object -ComObject WScript.Shell\n"+
			"$shortcut = $shell.CreateShortcut('%s')\n"+
			"$shortcut.TargetPath = '%s'\n"+
			"$shortcut.WorkingDirectory = '%s'\n"+
			"$shortcut.Description = 'chast'\n"+
			"$shortcut.Save()\n",
		psQuote(lnk), psQuote(target), psQuote(opts.Root))
	if out, err := runPowerShell(script); err != nil {
		return fmt.Errorf("create the Start Menu shortcut: %w (%s)", err, firstLine(out))
	}
	return nil
}

func removeShortcut(opts Options) {
	if path, err := shortcutPath(opts); err == nil {
		_ = os.Remove(path)
	}
}

func psQuote(value string) string {
	return strings.ReplaceAll(value, "'", "''")
}

// runPowerShell passes the script as UTF-16LE base64 so paths with spaces,
// quotes or non-ASCII characters need no command-line escaping.
func runPowerShell(script string) (string, error) {
	cmd := exec.Command("powershell.exe", "-NoProfile", "-NonInteractive", "-EncodedCommand", encodePowerShell(script))
	cmd.SysProcAttr = &syscall.SysProcAttr{HideWindow: true}
	out, err := cmd.CombinedOutput()
	return strings.TrimSpace(string(out)), err
}

func encodePowerShell(script string) string {
	encoded := utf16.Encode([]rune(script))
	raw := make([]byte, len(encoded)*2)
	for i, unit := range encoded {
		raw[i*2] = byte(unit)
		raw[i*2+1] = byte(unit >> 8)
	}
	return base64.StdEncoding.EncodeToString(raw)
}

func run(name string, args ...string) (string, error) {
	cmd := exec.Command(name, args...)
	cmd.SysProcAttr = &syscall.SysProcAttr{HideWindow: true}
	out, err := cmd.CombinedOutput()
	return strings.TrimSpace(string(out)), err
}

func serviceInstalled() bool {
	_, err := run("sc.exe", "query", "chast-host")
	return err == nil
}

func serviceCommand() (string, error) {
	manager, err := mgr.Connect()
	if err != nil {
		return "", err
	}
	defer manager.Disconnect()
	service, err := manager.OpenService("chast-host")
	if err != nil {
		return "", err
	}
	defer service.Close()
	config, err := service.Config()
	if err != nil {
		return "", err
	}
	return config.BinaryPathName, nil
}

func checkServiceOwnership(root string) error {
	command, err := serviceCommandProbe()
	if err != nil {
		return fmt.Errorf("read the chast-host service image: %w", err)
	}
	args, err := windows.DecomposeCommandLine(command)
	expected := filepath.Join(root, "chast-service.exe")
	if err != nil || len(args) != 2 || args[1] != "--run" ||
		!filepath.IsAbs(args[0]) || !samePath(args[0], expected) {
		return fmt.Errorf("the chast-host service does not belong to install root %s (image: %s)", root, command)
	}
	return nil
}

// inside reports whether path is root or below it.
func inside(path, root string) bool {
	path = strings.ToLower(filepath.Clean(path))
	root = strings.ToLower(filepath.Clean(root))
	return path == root || strings.HasPrefix(path, root+string(filepath.Separator))
}

// pruneTree deletes everything under dir except keep.
func pruneTree(dir, keep string) error {
	entries, err := os.ReadDir(dir)
	if err != nil {
		return err
	}
	for _, entry := range entries {
		path := filepath.Join(dir, entry.Name())
		if samePath(path, keep) {
			continue
		}
		if entry.IsDir() {
			if err := pruneTree(path, keep); err != nil {
				return err
			}
			if err := os.Remove(path); err != nil {
				return err
			}
			continue
		}
		if err := os.Remove(path); err != nil {
			return err
		}
	}
	return nil
}

func quoteForCmd(path string) string {
	return `"` + path + `"`
}

func firstLine(out string) string {
	if out == "" {
		return "no output"
	}
	if i := strings.IndexByte(out, '\n'); i >= 0 {
		out = out[:i]
	}
	return strings.TrimSpace(out)
}
