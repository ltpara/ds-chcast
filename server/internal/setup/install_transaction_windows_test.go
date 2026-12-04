package setup

import (
	"archive/zip"
	"fmt"
	"os"
	"path/filepath"
	"reflect"
	"strings"
	"testing"

	"golang.org/x/sys/windows"
	"golang.org/x/sys/windows/registry"
)

func stubInstallPreflight(t *testing.T) {
	t.Helper()
	previousProcesses := probeProcesses
	previousReboot := probePendingReboot
	previousVersion := probeInstalledVersion
	previousSpace := probeFreeSpace
	t.Cleanup(func() {
		probeProcesses = previousProcesses
		probePendingReboot = previousReboot
		probeInstalledVersion = previousVersion
		probeFreeSpace = previousSpace
	})
	probeProcesses = func() ([]string, error) { return nil, nil }
	probePendingReboot = func() ([]string, error) { return nil, nil }
	probeInstalledVersion = func(Options) (string, error) { return "1.0.0", nil }
	probeFreeSpace = func(_ *uint16, available, total, free *uint64) error {
		*available = 1 << 30
		*total = 1 << 30
		*free = 1 << 30
		return nil
	}
}

func makeOrderedZip(t *testing.T, path string, names []string) {
	t.Helper()
	file, err := os.Create(path)
	if err != nil {
		t.Fatal(err)
	}
	writer := zip.NewWriter(file)
	for _, name := range names {
		entry, err := writer.Create(name)
		if err != nil {
			t.Fatal(err)
		}
		if _, err := entry.Write([]byte("new release")); err != nil {
			t.Fatal(err)
		}
	}
	if err := writer.Close(); err != nil {
		t.Fatal(err)
	}
	if err := file.Close(); err != nil {
		t.Fatal(err)
	}
}

func TestInstallLockedFileRestoresAllReplacedFiles(t *testing.T) {
	stubInstallPreflight(t)
	fixture := t.TempDir()
	root := filepath.Join(fixture, "installed")
	if err := os.Mkdir(root, 0o700); err != nil {
		t.Fatal(err)
	}
	names := []string{"chast-host.exe", "chast_viewer.exe", "chast-tunnel.exe", "flutter_windows.dll", "blocked.dll"}
	for _, name := range names {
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
	archive := filepath.Join(fixture, "release.zip")
	makeOrderedZip(t, archive, append(names[:len(names)-1], "new/sub/asset.bin", "blocked.dll"))
	err = Install(openZip(t, archive), Options{Root: root, Version: "2.0.0", LogPath: filepath.Join(fixture, "install.log")})
	if err == nil || !strings.Contains(err.Error(), "blocked.dll") || strings.Contains(err.Error(), "restoring the previous installation also failed") {
		t.Fatalf("locked file failure = %v", err)
	}
	for _, name := range names {
		body, err := os.ReadFile(filepath.Join(root, name))
		if err != nil || string(body) != "old release" {
			t.Fatalf("%s after rollback = %q, %v", name, body, err)
		}
	}
	if _, err := os.Stat(filepath.Join(root, "new")); !os.IsNotExist(err) {
		t.Fatalf("new directories survived rollback: %v", err)
	}
	entries, err := os.ReadDir(root)
	if err != nil || len(entries) != len(names) {
		t.Fatalf("unexpected rollback residue: %v, %v", entries, err)
	}
}

func TestInstallRegistrationFailureRestoresFilesAndRegistry(t *testing.T) {
	stubInstallPreflight(t)
	fixture := t.TempDir()
	root := filepath.Join(fixture, "installed")
	if err := os.Mkdir(root, 0o700); err != nil {
		t.Fatal(err)
	}
	for _, name := range []string{"chast-host.exe", "chast-setup.exe", "unrelated.txt"} {
		if err := os.WriteFile(filepath.Join(root, name), []byte("old release"), 0o600); err != nil {
			t.Fatal(err)
		}
	}
	appID := fmt.Sprintf("chast-rollback-%s", filepath.Base(filepath.Dir(fixture)))
	opts := Options{Root: root, AppID: appID, Version: "2.0.0", Register: true, Protocol: true,
		ProtocolScheme: "chast-rollback-" + filepath.Base(filepath.Dir(fixture)), LogPath: filepath.Join(fixture, "install.log")}
	registrationPath, err := uninstallKey(opts)
	if err != nil {
		t.Fatal(err)
	}
	path := registrationPath[5:]
	key, _, err := registry.CreateKey(registry.CURRENT_USER, path, registry.ALL_ACCESS)
	if err != nil {
		t.Fatal(err)
	}
	if err := key.SetStringValue("DisplayVersion", "1.0.0"); err != nil {
		t.Fatal(err)
	}
	if err := key.SetBinaryValue("ExistingMetadata", []byte{1, 2, 3}); err != nil {
		t.Fatal(err)
	}
	key.Close()
	t.Cleanup(func() { deleteRegistryTree(registry.CURRENT_USER, path) })
	before, err := snapshotRegistry(registry.CURRENT_USER, path, 0)
	if err != nil {
		t.Fatal(err)
	}
	archive := filepath.Join(fixture, "release.zip")
	makeOrderedZip(t, archive, []string{"chast-host.exe", "new/sub/asset.bin"})
	sourcePath := filepath.Join(fixture, "installer.bin")
	if err := os.WriteFile(sourcePath, []byte("new installer"), 0o600); err != nil {
		t.Fatal(err)
	}
	source, err := os.Open(sourcePath)
	if err != nil {
		t.Fatal(err)
	}
	defer source.Close()
	opts.SourceFile = source
	err = Install(openZip(t, archive), opts)
	if err == nil || !strings.Contains(err.Error(), "register the URL scheme") || strings.Contains(err.Error(), "restoring the previous installation also failed") {
		t.Fatalf("registration failure = %v", err)
	}
	after, err := snapshotRegistry(registry.CURRENT_USER, path, 0)
	if err != nil || !reflect.DeepEqual(before, after) {
		t.Fatalf("registration was not restored: before=%+v after=%+v error=%v", before, after, err)
	}
	for _, name := range []string{"chast-host.exe", "chast-setup.exe", "unrelated.txt"} {
		body, err := os.ReadFile(filepath.Join(root, name))
		if err != nil || string(body) != "old release" {
			t.Fatalf("%s after registration failure = %q, %v", name, body, err)
		}
	}
	if _, err := os.Stat(filepath.Join(root, "new")); !os.IsNotExist(err) {
		t.Fatalf("new directory survived registration failure: %v", err)
	}
}

func TestPerUserUninstallNeverQueriesMachineService(t *testing.T) {
	root := t.TempDir()
	if err := os.WriteFile(filepath.Join(root, "chast-service.exe"), []byte("must never execute"), 0o600); err != nil {
		t.Fatal(err)
	}
	previous := serviceInstalledProbe
	t.Cleanup(func() { serviceInstalledProbe = previous })
	serviceInstalledProbe = func() bool {
		t.Fatal("a per-user uninstall queried the machine service")
		return true
	}
	stubKnownFolder(t, windows.FOLDERID_Programs, filepath.Join(root, "programs"))
	opts := Options{Root: root, AppID: "chast-uninstall-" + filepath.Base(filepath.Dir(root)), ProtocolScheme: "chast-uninstall-" + filepath.Base(filepath.Dir(root))}
	if err := platformUninstall(opts); err != nil {
		t.Fatal(err)
	}
}

func TestPrepareInstallRejectsServiceFromAnotherRoot(t *testing.T) {
	root := t.TempDir()
	previousInstalled := serviceInstalledProbe
	previousCommand := serviceCommandProbe
	previousStatus := serviceStatusProbe
	t.Cleanup(func() {
		serviceInstalledProbe = previousInstalled
		serviceCommandProbe = previousCommand
		serviceStatusProbe = previousStatus
	})
	serviceInstalledProbe = func() bool { return true }
	serviceCommandProbe = func() (string, error) {
		return quoteForCmd(filepath.Join(root, "other", "chast-service.exe")) + " --run", nil
	}
	serviceStatusProbe = func() string {
		t.Fatal("the other installation's service lifecycle was queried")
		return "Running"
	}
	if _, err := prepareInstall(Options{Machine: true, Root: root}); err == nil || !strings.Contains(err.Error(), "does not belong") {
		t.Fatalf("another service root was accepted: %v", err)
	}
}

func TestRegistryRollbackRestoresProtocolSubkeysAndShortcut(t *testing.T) {
	fixture := t.TempDir()
	stubKnownFolder(t, windows.FOLDERID_Programs, fixture)
	opts := Options{Protocol: true, Shortcut: true, ProtocolScheme: "chast-rollback-" + filepath.Base(filepath.Dir(fixture))}
	registrationPath, err := protocolKey(opts)
	if err != nil {
		t.Fatal(err)
	}
	path := registrationPath[5:]
	key, _, err := registry.CreateKey(registry.CURRENT_USER, path+`\shell\open\command`, registry.ALL_ACCESS)
	if err != nil {
		t.Fatal(err)
	}
	if err := key.SetStringValue("", "old command"); err != nil {
		t.Fatal(err)
	}
	key.Close()
	t.Cleanup(func() { deleteRegistryTree(registry.CURRENT_USER, path) })
	shortcut := filepath.Join(fixture, "chast.lnk")
	if err := os.WriteFile(shortcut, []byte("old shortcut"), 0o600); err != nil {
		t.Fatal(err)
	}
	before, err := snapshotRegistry(registry.CURRENT_USER, path, 0)
	if err != nil {
		t.Fatal(err)
	}
	backup, err := snapshotInstallRegistration(opts)
	if err != nil {
		t.Fatal(err)
	}
	defer backup.discard()
	key, _, err = registry.CreateKey(registry.CURRENT_USER, path+`\new\subkey`, registry.ALL_ACCESS)
	if err != nil {
		t.Fatal(err)
	}
	key.Close()
	key, err = registry.OpenKey(registry.CURRENT_USER, path+`\shell\open\command`, registry.SET_VALUE)
	if err != nil {
		t.Fatal(err)
	}
	if err := key.SetStringValue("", "new command"); err != nil {
		t.Fatal(err)
	}
	key.Close()
	if err := os.WriteFile(shortcut, []byte("new shortcut"), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := backup.restore(); err != nil {
		t.Fatal(err)
	}
	after, err := snapshotRegistry(registry.CURRENT_USER, path, 0)
	if err != nil || !reflect.DeepEqual(before, after) {
		t.Fatalf("protocol snapshot was not restored: %v", err)
	}
	if body, err := os.ReadFile(shortcut); err != nil || string(body) != "old shortcut" {
		t.Fatalf("shortcut after rollback = %q, %v", body, err)
	}
}
