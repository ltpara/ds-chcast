package api_test

import (
	"bytes"
	"crypto/sha256"
	"encoding/json"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"testing"
	"time"
)

// Metadata survives a viewer exit even when the test was checking another
// condition. Do not serialize exec.Cmd: arguments and environment contain
// account credentials in some native acceptance modes.
type nativeProcessDiagnostics struct {
	Version          int        `json:"version"`
	Executable       string     `json:"executable"`
	ExecutableSHA256 string     `json:"executable_sha256"`
	PID              int        `json:"pid"`
	StartedAt        time.Time  `json:"started_at"`
	ExitedAt         *time.Time `json:"exited_at,omitempty"`
	State            string     `json:"state"`
	ExitCodeUnsigned *uint32    `json:"exit_code_unsigned,omitempty"`
	ExitCodeSigned   *int32     `json:"exit_code_signed,omitempty"`
	ExitCodeHex      string     `json:"exit_code_hex,omitempty"`
	CleanupRequested bool       `json:"cleanup_requested"`
}

func newNativeProcessDiagnostics(binary string) (nativeProcessDiagnostics, error) {
	file, err := os.Open(binary)
	if err != nil {
		return nativeProcessDiagnostics{}, fmt.Errorf("open diagnostic executable: %w", err)
	}
	defer file.Close()
	digest := sha256.New()
	if _, err := io.Copy(digest, file); err != nil {
		return nativeProcessDiagnostics{}, fmt.Errorf("hash diagnostic executable: %w", err)
	}
	return nativeProcessDiagnostics{
		Version: 1, Executable: filepath.Base(binary),
		ExecutableSHA256: fmt.Sprintf("%x", digest.Sum(nil)),
		StartedAt:        time.Now().UTC(), State: "running",
	}, nil
}

func (report *nativeProcessDiagnostics) finish(state *os.ProcessState, cleanupRequested bool) {
	now := time.Now().UTC()
	report.ExitedAt = &now
	report.State = "exited"
	report.CleanupRequested = cleanupRequested
	if state == nil {
		report.State = "wait_status_unavailable"
		return
	}
	// Preserve every bit of the Windows DWORD, including NTSTATUS values
	// above INT32_MAX, independently of Go's signed int representation.
	unsigned := uint32(state.ExitCode())
	signed := int32(unsigned)
	report.ExitCodeUnsigned = &unsigned
	report.ExitCodeSigned = &signed
	report.ExitCodeHex = fmt.Sprintf("0x%08X", unsigned)
	// An exception-shaped status is not proof of a crash: ExitProcess and
	// TerminateProcess can return it too. cleanup_requested likewise does
	// not prove that cleanup caused an exit already racing with that request.
}

func (report nativeProcessDiagnostics) save(path string) error {
	data, err := json.MarshalIndent(report, "", "  ")
	if err != nil {
		return err
	}
	file, err := os.CreateTemp(filepath.Dir(path), ".process-exit-*.tmp")
	if err != nil {
		return err
	}
	temporary := file.Name()
	defer os.Remove(temporary)
	if _, err = file.Write(append(data, '\n')); err != nil {
		file.Close()
		return err
	}
	if err = file.Sync(); err != nil {
		file.Close()
		return err
	}
	if err = file.Close(); err != nil {
		return err
	}
	return os.Rename(temporary, path)
}

func readNativeProcessDiagnostics(t *testing.T, path string) nativeProcessDiagnostics {
	t.Helper()
	data, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	var report nativeProcessDiagnostics
	if err := json.Unmarshal(data, &report); err != nil {
		t.Fatal(err)
	}
	return report
}

func TestNativeProcessDiagnosticsRetainExitEvidence(t *testing.T) {
	for _, exit := range []struct {
		name    string
		command string
		code    uint32
	}{
		{"success", "exit 0", 0},
		{"explicit-error", "exit 37", 37},
		{"exception-shaped-status", "exit -1073741819", 0xc0000005},
	} {
		t.Run(exit.name, func(t *testing.T) {
			dir := t.TempDir()
			process := startNativeProcess(t, dir, exit.name, "cmd.exe", "", "/D", "/C", exit.command)
			select {
			case <-process.done:
			case <-time.After(5 * time.Second):
				t.Fatal("fixture did not exit")
			}
			report := readNativeProcessDiagnostics(t, filepath.Join(dir, exit.name+"-process-exit.json"))
			if report.State != "exited" || report.ExitCodeUnsigned == nil || *report.ExitCodeUnsigned != exit.code ||
				report.ExitCodeSigned == nil || *report.ExitCodeSigned != int32(exit.code) ||
				report.ExitCodeHex != fmt.Sprintf("0x%08X", exit.code) {
				t.Fatalf("incorrect exit evidence: %+v", report)
			}
			if report.PID != process.cmd.Process.Pid || report.ExitedAt == nil ||
				report.ExitedAt.Before(report.StartedAt) || report.Executable != "cmd.exe" ||
				len(report.ExecutableSHA256) != 64 || report.CleanupRequested {
				t.Fatalf("incorrect process identity: %+v", report)
			}
		})
	}
}

func TestNativeProcessDiagnosticsRecordCleanup(t *testing.T) {
	dir := t.TempDir()
	// Keep a fixture alive so the running snapshot is observable. taskkill
	// targets only the exact process tree owned by this test.
	process := startNativeProcess(t, dir, "cleanup", "powershell.exe", "",
		"-NoProfile", "-NonInteractive", "-Command", "Start-Sleep -Seconds 60")
	path := filepath.Join(dir, "cleanup-process-exit.json")
	report := readNativeProcessDiagnostics(t, path)
	if report.State != "running" || report.ExitCodeUnsigned != nil || report.ExitedAt != nil {
		t.Fatalf("incorrect running evidence: %+v", report)
	}
	process.stop(t)
	report = readNativeProcessDiagnostics(t, path)
	if report.State != "exited" || !report.CleanupRequested || report.ExitedAt == nil {
		t.Fatalf("cleanup evidence missing: %+v", report)
	}
}

func TestNativeProcessDiagnosticsExcludeCredentials(t *testing.T) {
	dir := t.TempDir()
	process := startNativeProcessWithEnv(t, dir, "secrets", "cmd.exe", "stdin-password",
		append(os.Environ(), "CHAST_TEST_SECRET=environment-password"), false,
		"/D", "/C", "rem command-line-password")
	select {
	case <-process.done:
	case <-time.After(5 * time.Second):
		t.Fatal("fixture did not exit")
	}
	data, err := os.ReadFile(filepath.Join(dir, "secrets-process-exit.json"))
	if err != nil {
		t.Fatal(err)
	}
	var fields map[string]any
	if err := json.Unmarshal(data, &fields); err != nil {
		t.Fatal(err)
	}
	for _, field := range []string{"args", "environment", "stdin", "command_line", "error"} {
		if _, exists := fields[field]; exists {
			t.Fatalf("credential-bearing field %q in report", field)
		}
	}
	for _, secret := range []string{"stdin-password", "environment-password", "command-line-password"} {
		if bytes.Contains(data, []byte(secret)) {
			t.Fatalf("secret %q in report", secret)
		}
	}
}
