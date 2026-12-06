package setup

import (
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"golang.org/x/sys/windows"
)

func stubDriverInstallEnvironment(t *testing.T, fixture string) {
	t.Helper()
	// Machine installs take the machine-wide registration lock; use a lock
	// directory private to this test.
	isolateInstallLocks(t)
	stubInstallPreflight(t)
	previousElevation := probeElevation
	previousRoot := probeMachineRoot
	previousService := serviceInstalledProbe
	previousDriver := probeVdisplayCommand
	t.Cleanup(func() {
		probeElevation = previousElevation
		probeMachineRoot = previousRoot
		serviceInstalledProbe = previousService
		probeVdisplayCommand = previousDriver
	})
	probeElevation = func() bool { return true }
	probeMachineRoot = func(string) error { return nil }
	serviceInstalledProbe = func() bool { return false }
	probeVdisplayCommand = func(string, ...string) (string, error) {
		t.Fatal("test did not replace the driver command")
		return "", errors.New("unexpected driver invocation")
	}
	stubKnownFolder(t, windows.FOLDERID_ProgramData, fixture)
	stubKnownFolder(t, windows.FOLDERID_CommonPrograms, filepath.Join(fixture, "shortcuts"))
}

func driverInstallFixture(t *testing.T, fixture string) (*Payload, Options) {
	t.Helper()
	archive := filepath.Join(fixture, "payload.zip")
	makeZip(t, archive, map[string]string{
		"chast-host.exe": "new host", "chast-service.exe": "not an executable",
		"chast_viewer.exe": "new viewer", "drivers/usbmmidd_v2/package.bin": "driver package",
	})
	sourcePath := filepath.Join(fixture, "installer.bin")
	if err := os.WriteFile(sourcePath, []byte("new installer"), 0o600); err != nil {
		t.Fatal(err)
	}
	source, err := os.Open(sourcePath)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { source.Close() })
	return openZip(t, archive), Options{Root: filepath.Join(fixture, "installed"), Machine: true,
		Version: "2.0.0", VirtualDisplay: true, VirtualDisplayCount: 2, SourceFile: source,
		LogPath: filepath.Join(fixture, "install.log")}
}

func TestDriverNotInvokedWhenServiceInstallationFails(t *testing.T) {
	fixture := t.TempDir()
	stubDriverInstallEnvironment(t, fixture)
	payload, opts := driverInstallFixture(t, fixture)
	opts.Service = true
	called := false
	probeVdisplayCommand = func(string, ...string) (string, error) {
		called = true
		return "", nil
	}
	err := Install(payload, opts)
	if err == nil || !strings.Contains(err.Error(), "chast-service --install") || errors.Is(err, ErrInstallRecoveryRequired) {
		t.Fatalf("expected ordinary service failure before driver finalization: %v", err)
	}
	if called {
		t.Fatal("driver committed before a failing service installation")
	}
	if _, err := os.Stat(opts.Root); !os.IsNotExist(err) {
		t.Fatalf("reversible failure did not remove the new install root: %v", err)
	}
}

func TestDriverNotInvokedWhenRegistrationFails(t *testing.T) {
	fixture := t.TempDir()
	stubDriverInstallEnvironment(t, fixture)
	_, opts := driverInstallFixture(t, fixture)
	opts.Shortcut = true
	archive := filepath.Join(fixture, "missing-viewer.zip")
	makeZip(t, archive, map[string]string{"chast-host.exe": "new host", "drivers/usbmmidd_v2/package.bin": "driver"})
	called := false
	probeVdisplayCommand = func(string, ...string) (string, error) { called = true; return "", nil }
	err := Install(openZip(t, archive), opts)
	if err == nil || !strings.Contains(err.Error(), "create the shortcut") || errors.Is(err, ErrInstallRecoveryRequired) {
		t.Fatalf("expected ordinary registration failure: %v", err)
	}
	if called {
		t.Fatal("driver committed before failed registration")
	}
	if _, err := os.Stat(opts.Root); !os.IsNotExist(err) {
		t.Fatalf("registration failure left new files behind: %v", err)
	}
}

func TestDriverInputsValidatedBeforeRegistration(t *testing.T) {
	fixture := t.TempDir()
	stubDriverInstallEnvironment(t, fixture)
	_, opts := driverInstallFixture(t, fixture)
	opts.Shortcut = true
	archive := filepath.Join(fixture, "missing-driver.zip")
	makeZip(t, archive, map[string]string{"chast-host.exe": "new host", "chast_viewer.exe": "new viewer"})
	err := Install(openZip(t, archive), opts)
	if err == nil || !strings.Contains(err.Error(), "driver package") || errors.Is(err, ErrInstallRecoveryRequired) {
		t.Fatalf("missing driver package result: %v", err)
	}
	shortcut, pathErr := shortcutPath(opts)
	if pathErr != nil {
		t.Fatal(pathErr)
	}
	if _, err := os.Stat(shortcut); !os.IsNotExist(err) {
		t.Fatalf("registration ran before driver input validation: %v", err)
	}
	if _, err := os.Stat(opts.Root); !os.IsNotExist(err) {
		t.Fatalf("invalid driver input was not rolled back: %v", err)
	}
}

func TestDriverFailureKeepsRecoveryToolsAndPreviousVersionBackup(t *testing.T) {
	for _, upgrade := range []bool{false, true} {
		name := "fresh"
		if upgrade {
			name = "upgrade"
		}
		t.Run(name, func(t *testing.T) {
			fixture := t.TempDir()
			stubDriverInstallEnvironment(t, fixture)
			payload, opts := driverInstallFixture(t, fixture)
			opts.Shortcut = true
			if upgrade {
				if err := os.MkdirAll(opts.Root, 0o700); err != nil {
					t.Fatal(err)
				}
				for _, name := range []string{"chast-host.exe", "chast_viewer.exe", "chast-setup.exe"} {
					if err := os.WriteFile(filepath.Join(opts.Root, name), []byte("old release"), 0o600); err != nil {
						t.Fatal(err)
					}
				}
			}
			shortcut, err := shortcutPath(opts)
			if err != nil {
				t.Fatal(err)
			}
			statePath := filepath.Join(fixture, "driver-state.json")
			probeVdisplayCommand = func(command string, args ...string) (string, error) {
				if command != filepath.Join(opts.Root, "chast-host.exe") || len(args) != 6 || args[0] != "--vdisplay" || args[1] != "install" || args[5] != "2" {
					t.Fatalf("unexpected driver command: %s %v", command, args)
				}
				if _, err := os.Stat(shortcut); err != nil {
					t.Fatalf("driver ran before shortcut registration: %v", err)
				}
				if err := os.WriteFile(statePath, []byte(`{"owned":true}`), 0o600); err != nil {
					t.Fatal(err)
				}
				return "adapter registered", errors.New("monitor activation failed")
			}
			err = Install(payload, opts)
			if !errors.Is(err, ErrInstallRecoveryRequired) || !strings.Contains(err.Error(), opts.Root) || !strings.Contains(err.Error(), "--vdisplay status") {
				t.Fatalf("uncertain driver outcome was not reported with recovery tools: %v", err)
			}
			for name, want := range map[string]string{"chast-host.exe": "new host", "chast_viewer.exe": "new viewer", "chast-setup.exe": "new installer", "drivers/usbmmidd_v2/package.bin": "driver package"} {
				body, err := os.ReadFile(filepath.Join(opts.Root, name))
				if err != nil || string(body) != want {
					t.Fatalf("recovery file %s = %q, %v", name, body, err)
				}
			}
			if _, err := os.Stat(shortcut); err != nil {
				t.Fatalf("recovery registration was removed: %v", err)
			}
			if _, err := os.Stat(statePath); err != nil {
				t.Fatal(err)
			}
			// A fresh install has no previous files, so no empty clause.
			if strings.Contains(err.Error(), "previous files backup") != upgrade {
				t.Fatalf("previous files backup clause (upgrade=%t): %v", upgrade, err)
			}
			records, recordErr := filepath.Glob(filepath.Join(opts.Root, ".chast-install-recovery-*.json"))
			if recordErr != nil || len(records) != 1 || !strings.Contains(err.Error(), records[0]) {
				t.Fatalf("recovery metadata not retained or reported: %v, %v", records, recordErr)
			}
			body, recordErr := os.ReadFile(records[0])
			if recordErr != nil {
				t.Fatal(recordErr)
			}
			var record map[string]any
			if recordErr := json.Unmarshal(body, &record); recordErr != nil {
				t.Fatal(recordErr)
			}
			if record["root"] != opts.Root || record["release_version"] != opts.Version || record["registration"] == nil {
				t.Fatalf("incomplete recovery record: %s", body)
			}
			backups, err := filepath.Glob(filepath.Join(opts.Root, ".chast-install-backup-*"))
			if err != nil {
				t.Fatal(err)
			}
			if upgrade {
				if len(backups) != 1 {
					t.Fatalf("previous version backup lost: %v", backups)
				}
				entries, err := os.ReadDir(backups[0])
				if err != nil || len(entries) != 3 {
					t.Fatalf("backup contents: %v, %v", entries, err)
				}
				for _, entry := range entries {
					body, err := os.ReadFile(filepath.Join(backups[0], entry.Name()))
					if err != nil || string(body) != "old release" {
						t.Fatalf("previous release not retained: %q, %v", body, err)
					}
				}
				fileRecord := record["files"].(map[string]any)
				mappings := fileRecord["files"].([]any)
				if len(mappings) != 3 {
					t.Fatalf("previous file mappings lost: %s", body)
				}
				for _, mapping := range mappings {
					file := mapping.(map[string]any)
					if !strings.HasPrefix(file["original"].(string), opts.Root+string(filepath.Separator)) ||
						!strings.HasPrefix(file["saved"].(string), backups[0]+string(filepath.Separator)) {
						t.Fatalf("invalid backup mapping: %v", file)
					}
				}
			}
			logBody, err := os.ReadFile(opts.LogPath)
			if err != nil || strings.Contains(string(logBody), "install completed") {
				t.Fatalf("driver failure reported success: %s, %v", logBody, err)
			}
		})
	}
}

func TestSuccessfulDriverFinalizationCommitsLast(t *testing.T) {
	fixture := t.TempDir()
	stubDriverInstallEnvironment(t, fixture)
	payload, opts := driverInstallFixture(t, fixture)
	opts.Shortcut = true
	if err := os.MkdirAll(opts.Root, 0o700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(opts.Root, "chast-host.exe"), []byte("old host"), 0o600); err != nil {
		t.Fatal(err)
	}
	shortcut, err := shortcutPath(opts)
	if err != nil {
		t.Fatal(err)
	}
	called := 0
	probeVdisplayCommand = func(string, ...string) (string, error) {
		called++
		if _, err := os.Stat(shortcut); err != nil {
			t.Fatalf("driver ran before registration: %v", err)
		}
		return "driver installed", nil
	}
	if err := Install(payload, opts); err != nil {
		t.Fatal(err)
	}
	if called != 1 {
		t.Fatalf("driver invoked %d times", called)
	}
	backups, err := filepath.Glob(filepath.Join(opts.Root, ".chast-install-backup-*"))
	if err != nil || len(backups) != 0 {
		t.Fatalf("successful finalization left backups: %v, %v", backups, err)
	}
	logBody, err := os.ReadFile(opts.LogPath)
	if err != nil {
		t.Fatal(err)
	}
	if strings.Index(string(logBody), "virtual display driver installed") > strings.Index(string(logBody), "install completed") {
		t.Fatal("install was committed before driver finalization")
	}
}

func recoveryRecords(t *testing.T, root string) []string {
	t.Helper()
	records, err := filepath.Glob(filepath.Join(root, ".chast-install-recovery-*.json"))
	if err != nil {
		t.Fatal(err)
	}
	return records
}

func TestDriverRecoveryKeepsShortcutBackupUntilALaterInstallSucceeds(t *testing.T) {
	fixture := t.TempDir()
	stubDriverInstallEnvironment(t, fixture)
	payload, opts := driverInstallFixture(t, fixture)
	opts.Shortcut = true
	shortcut, err := shortcutPath(opts)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(filepath.Dir(shortcut), 0o700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(shortcut, []byte("old shortcut"), 0o600); err != nil {
		t.Fatal(err)
	}
	driverErr := errors.New("monitor activation failed")
	probeVdisplayCommand = func(string, ...string) (string, error) { return "", driverErr }
	if err := Install(payload, opts); !errors.Is(err, ErrInstallRecoveryRequired) {
		t.Fatalf("uncertain driver outcome: %v", err)
	}
	records := recoveryRecords(t, opts.Root)
	if len(records) != 1 {
		t.Fatalf("recovery records: %v", records)
	}
	body, err := os.ReadFile(records[0])
	if err != nil {
		t.Fatal(err)
	}
	var record struct {
		Registration struct {
			Shortcut struct {
				Directory string `json:"directory"`
				Files     []struct {
					Original string `json:"original"`
					Saved    string `json:"saved"`
				} `json:"files"`
			} `json:"shortcut"`
		} `json:"registration"`
	}
	if err := json.Unmarshal(body, &record); err != nil {
		t.Fatal(err)
	}
	saved := record.Registration.Shortcut
	// The shortcut backup must survive %TEMP% cleanup with the record.
	if filepath.Dir(saved.Directory) != opts.Root || len(saved.Files) != 1 || saved.Files[0].Original != shortcut ||
		filepath.Dir(saved.Files[0].Saved) != saved.Directory {
		t.Fatalf("shortcut backup not kept beside the recovery record: %s", body)
	}
	if previous, err := os.ReadFile(saved.Files[0].Saved); err != nil || string(previous) != "old shortcut" {
		t.Fatalf("shortcut backup = %q, %v", previous, err)
	}
	// A later install that fails again keeps the earlier evidence.
	var messages []string
	opts.Logf = func(format string, args ...any) { messages = append(messages, fmt.Sprintf(format, args...)) }
	if err := Install(openZip(t, filepath.Join(fixture, "payload.zip")), opts); !errors.Is(err, ErrInstallRecoveryRequired) {
		t.Fatalf("second uncertain driver outcome: %v", err)
	}
	if !strings.Contains(strings.Join(messages, "\n"), records[0]) {
		t.Fatalf("pending recovery record was not reported: %v", messages)
	}
	if again := recoveryRecords(t, opts.Root); len(again) != 2 {
		t.Fatalf("failed retry removed recovery evidence: %v", again)
	}
	if _, err := os.Stat(saved.Files[0].Saved); err != nil {
		t.Fatalf("failed retry removed the shortcut backup: %v", err)
	}
	// A completed install supersedes every earlier record and backup.
	probeVdisplayCommand = func(string, ...string) (string, error) { return "driver installed", nil }
	if err := Install(openZip(t, filepath.Join(fixture, "payload.zip")), opts); err != nil {
		t.Fatal(err)
	}
	if left := recoveryRecords(t, opts.Root); len(left) != 0 {
		t.Fatalf("obsolete recovery records kept: %v", left)
	}
	if backups, err := filepath.Glob(filepath.Join(opts.Root, ".chast-install-backup-*")); err != nil || len(backups) != 0 {
		t.Fatalf("obsolete backups kept: %v, %v", backups, err)
	}
}

func TestDriverRecoverySurvivesReinstallWithoutDriverFinalization(t *testing.T) {
	fixture := t.TempDir()
	stubDriverInstallEnvironment(t, fixture)
	payload, opts := driverInstallFixture(t, fixture)
	if err := os.MkdirAll(opts.Root, 0o700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(opts.Root, "chast-host.exe"), []byte("old host"), 0o600); err != nil {
		t.Fatal(err)
	}
	calls := 0
	probeVdisplayCommand = func(string, ...string) (string, error) {
		calls++
		return "adapter registered", errors.New("monitor activation failed")
	}
	if err := Install(payload, opts); !errors.Is(err, ErrInstallRecoveryRequired) {
		t.Fatalf("uncertain driver outcome: %v", err)
	}
	records := recoveryRecords(t, opts.Root)
	if len(records) != 1 {
		t.Fatalf("recovery records: %v", records)
	}
	encoded, err := os.ReadFile(records[0])
	if err != nil {
		t.Fatal(err)
	}
	backups, err := recoveryBackupDirectories(records[0])
	if err != nil || len(backups) != 1 {
		t.Fatalf("recovery backups: %v, %v", backups, err)
	}
	for attempt := 0; attempt < 2; attempt++ {
		opts.VirtualDisplay = false
		err := Install(openZip(t, filepath.Join(fixture, "payload.zip")), opts)
		if !errors.Is(err, ErrInstallRecoveryRequired) || !strings.Contains(err.Error(), "no driver finalization ran") {
			t.Fatalf("file-only reinstall hid pending recovery: %v", err)
		}
		if calls != 1 {
			t.Fatalf("file-only reinstall invoked the driver %d times", calls)
		}
		body, err := os.ReadFile(records[0])
		if err != nil || string(body) != string(encoded) {
			t.Fatalf("file-only reinstall changed the recovery mapping: %v", err)
		}
		body, err = os.ReadFile(filepath.Join(backups[0], "000000"))
		if err != nil || string(body) != "old host" {
			t.Fatalf("file-only reinstall discarded the original backup: %q, %v", body, err)
		}
		log, err := os.ReadFile(opts.LogPath)
		if err != nil || strings.Contains(string(log), "install completed") {
			t.Fatalf("file-only reinstall reported complete recovery: %s, %v", log, err)
		}
	}
	opts.VirtualDisplay = true
	probeVdisplayCommand = func(string, ...string) (string, error) { calls++; return "driver installed", nil }
	if err := Install(openZip(t, filepath.Join(fixture, "payload.zip")), opts); err != nil {
		t.Fatal(err)
	}
	if calls != 2 || len(recoveryRecords(t, opts.Root)) != 0 {
		t.Fatal("successful driver retry did not retire the old recovery record")
	}
	if _, err := os.Stat(backups[0]); !os.IsNotExist(err) {
		t.Fatalf("successful driver retry did not retire the backup: %v", err)
	}
}
