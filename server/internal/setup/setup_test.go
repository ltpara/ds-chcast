package setup

import (
	"archive/zip"
	"encoding/binary"
	"encoding/json"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"testing"

	"github.com/ltpara/ds-chcast/server/internal/release"
)

func makeZip(t *testing.T, path string, files map[string]string) {
	t.Helper()
	out, err := os.Create(path)
	if err != nil {
		t.Fatal(err)
	}
	zw := zip.NewWriter(out)
	for name, body := range files {
		w, err := zw.Create(name)
		if err != nil {
			t.Fatal(err)
		}
		if _, err := w.Write([]byte(body)); err != nil {
			t.Fatal(err)
		}
	}
	if err := zw.Close(); err != nil {
		t.Fatal(err)
	}
	if err := out.Close(); err != nil {
		t.Fatal(err)
	}
}

func openZip(t *testing.T, path string) *Payload {
	t.Helper()
	payload, err := OpenPayload(path)
	if err != nil {
		t.Fatalf("OpenPayload: %v", err)
	}
	t.Cleanup(func() { payload.Close() })
	return payload
}

func hasEntry(entries []string, name string) bool {
	for _, entry := range entries {
		if entry == name {
			return true
		}
	}
	return false
}

func TestOpenPayloadReadsPlainZip(t *testing.T) {
	dir := t.TempDir()
	archive := filepath.Join(dir, "release.zip")
	makeZip(t, archive, map[string]string{
		"chast_viewer.exe": "viewer",
		"data/app.so":      "engine",
	})
	payload := openZip(t, archive)
	if payload.Files != 2 || payload.Bytes != int64(len("viewer")+len("engine")) {
		t.Fatalf("files=%d bytes=%d", payload.Files, payload.Bytes)
	}
	entries := payload.Entries()
	if len(entries) != 2 || !hasEntry(entries, "chast_viewer.exe") || !hasEntry(entries, "data/app.so") {
		t.Fatalf("entries=%v", entries)
	}
}

func TestAppendPayloadRoundtrip(t *testing.T) {
	dir := t.TempDir()
	stub := filepath.Join(dir, "chast-setup.exe")
	if err := os.WriteFile(stub, []byte("stub-bytes"), 0o755); err != nil {
		t.Fatal(err)
	}
	archive := filepath.Join(dir, "release.zip")
	makeZip(t, archive, map[string]string{"a.txt": "alpha", "sub/b.txt": "beta"})
	packed := filepath.Join(dir, "setup-full.exe")
	if err := AppendPayload(stub, archive, packed); err != nil {
		t.Fatalf("AppendPayload: %v", err)
	}
	payload, err := OpenSelf(packed)
	if err != nil {
		t.Fatalf("OpenSelf: %v", err)
	}
	defer payload.Close()
	entries := payload.Entries()
	if len(entries) != 2 || !hasEntry(entries, "a.txt") || !hasEntry(entries, "sub/b.txt") {
		t.Fatalf("entries=%v", entries)
	}
	if payload.Bytes != 9 {
		t.Fatalf("bytes=%d", payload.Bytes)
	}
}

func TestOpenSelfRejectsMissingOrTruncatedTrailer(t *testing.T) {
	dir := t.TempDir()
	plain := filepath.Join(dir, "plain.exe")
	if err := os.WriteFile(plain, []byte("MZ not a payload"), 0o755); err != nil {
		t.Fatal(err)
	}
	if _, err := OpenSelf(plain); err == nil {
		t.Fatal("a stub without a payload was accepted")
	}

	stub := filepath.Join(dir, "stub.exe")
	if err := os.WriteFile(stub, []byte("stub"), 0o755); err != nil {
		t.Fatal(err)
	}
	archive := filepath.Join(dir, "release.zip")
	makeZip(t, archive, map[string]string{"a.txt": "alpha"})
	packed := filepath.Join(dir, "packed.exe")
	if err := AppendPayload(stub, archive, packed); err != nil {
		t.Fatal(err)
	}
	raw, err := os.ReadFile(packed)
	if err != nil {
		t.Fatal(err)
	}
	binary.LittleEndian.PutUint64(raw[len(raw)-8:], uint64(len(raw)))
	if err := os.WriteFile(packed, raw, 0o755); err != nil {
		t.Fatal(err)
	}
	if _, err := OpenSelf(packed); err == nil || !strings.Contains(err.Error(), "truncated") {
		t.Fatalf("truncated payload error = %v", err)
	}
}

func TestOpenPayloadFileIgnoresAReplacedPath(t *testing.T) {
	dir := t.TempDir()
	stub := filepath.Join(dir, "stub.exe")
	if err := os.WriteFile(stub, []byte("stub"), 0o755); err != nil {
		t.Fatal(err)
	}
	archive := filepath.Join(dir, "release.zip")
	makeZip(t, archive, map[string]string{"original.txt": "original"})
	packed := filepath.Join(dir, "setup-full.exe")
	if err := AppendPayload(stub, archive, packed); err != nil {
		t.Fatal(err)
	}
	handle, err := os.Open(packed)
	if err != nil {
		t.Fatal(err)
	}
	defer handle.Close()

	// A second installer with the same name but a different payload stands in
	// for a replacement at the verified path.
	otherDir := t.TempDir()
	replacementArchive := filepath.Join(dir, "replacement.zip")
	makeZip(t, replacementArchive, map[string]string{"replacement.txt": "replacement"})
	replacement := filepath.Join(otherDir, filepath.Base(packed))
	if err := AppendPayload(stub, replacementArchive, replacement); err != nil {
		t.Fatal(err)
	}

	payload, err := OpenPayloadFile(handle)
	if err != nil {
		t.Fatalf("OpenPayloadFile: %v", err)
	}
	entries := payload.Entries()
	if len(entries) != 1 || entries[0] != "original.txt" {
		t.Fatalf("handle payload entries = %v, want the verified archive", entries)
	}
}

func TestExtractWritesAndOverwrites(t *testing.T) {
	dir := t.TempDir()
	archive := filepath.Join(dir, "release.zip")
	makeZip(t, archive, map[string]string{"a.txt": "one", "sub/b.txt": "two"})
	root := filepath.Join(dir, "root")
	payload := openZip(t, archive)
	if err := extract(payload, root, func(string, ...any) {}); err != nil {
		t.Fatalf("extract: %v", err)
	}
	if body, err := os.ReadFile(filepath.Join(root, "sub", "b.txt")); err != nil || string(body) != "two" {
		t.Fatalf("b.txt = %q, %v", body, err)
	}

	second := filepath.Join(dir, "second.zip")
	makeZip(t, second, map[string]string{"a.txt": "updated"})
	payload.Close()
	payload = openZip(t, second)
	if err := extract(payload, root, func(string, ...any) {}); err != nil {
		t.Fatalf("extract again: %v", err)
	}
	if body, err := os.ReadFile(filepath.Join(root, "a.txt")); err != nil || string(body) != "updated" {
		t.Fatalf("a.txt = %q, %v", body, err)
	}
	if _, err := os.Stat(filepath.Join(root, "a.txt.new")); !os.IsNotExist(err) {
		t.Fatalf("staging file left behind: %v", err)
	}
}

func TestExtractRejectsEscapingEntries(t *testing.T) {
	dir := t.TempDir()
	archive := filepath.Join(dir, "evil.zip")
	makeZip(t, archive, map[string]string{"../escaped.txt": "no"})
	payload := openZip(t, archive)
	err := extract(payload, filepath.Join(dir, "root"), func(string, ...any) {})
	if err == nil || !strings.Contains(err.Error(), "escapes") {
		t.Fatalf("traversal error = %v", err)
	}
	if _, statErr := os.Stat(filepath.Join(dir, "escaped.txt")); !os.IsNotExist(statErr) {
		t.Fatalf("escaping entry was written: %v", statErr)
	}
}

func TestExtractRejectsSymlinks(t *testing.T) {
	dir := t.TempDir()
	archive := filepath.Join(dir, "link.zip")
	out, err := os.Create(archive)
	if err != nil {
		t.Fatal(err)
	}
	zw := zip.NewWriter(out)
	header := &zip.FileHeader{Name: "link"}
	header.SetMode(os.ModeSymlink | 0o777)
	w, err := zw.CreateHeader(header)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := w.Write([]byte("target")); err != nil {
		t.Fatal(err)
	}
	if err := zw.Close(); err != nil {
		t.Fatal(err)
	}
	if err := out.Close(); err != nil {
		t.Fatal(err)
	}
	payload := openZip(t, archive)
	err = extract(payload, filepath.Join(dir, "root"), func(string, ...any) {})
	if err == nil || !strings.Contains(err.Error(), "is a link") {
		t.Fatalf("symlink error = %v", err)
	}
}

func TestSafeRoot(t *testing.T) {
	for _, bad := range []string{"", ".", "..", ".." + string(filepath.Separator) + "x"} {
		if _, err := safeRoot(bad); err == nil {
			t.Fatalf("safeRoot(%q) accepted", bad)
		}
	}
	if runtime.GOOS == "windows" {
		if _, err := safeRoot(`C:\`); err == nil {
			t.Fatal("safeRoot accepted a volume root")
		}
	}
	got, err := safeRoot(filepath.Join(t.TempDir(), "chast"))
	if err != nil || got == "" {
		t.Fatalf("safeRoot(root) = %q, %v", got, err)
	}
}

func TestAbsoluteRoot(t *testing.T) {
	if _, err := absoluteRoot("  "); err == nil {
		t.Fatal("an empty root was accepted")
	}
	got, err := absoluteRoot(filepath.Join("build", "chast"))
	if err != nil || !filepath.IsAbs(got) {
		t.Fatalf("relative root = %q, %v", got, err)
	}
	absolute := filepath.Join(t.TempDir(), "chast")
	if got, err := absoluteRoot(absolute); err != nil || got != filepath.Clean(absolute) {
		t.Fatalf("absolute root = %q, %v", got, err)
	}
}

func snapshotReleaseFixture(root string) (*installBackup, error) {
	var paths []string
	for _, name := range []string{"chast-host.exe", "chast-service.exe", release.ManifestName, release.SignatureName} {
		paths = append(paths, filepath.Join(root, name))
	}
	return snapshotFiles(paths)
}

func TestSnapshotServiceBinariesRestoresPreviousRelease(t *testing.T) {
	root := filepath.Join(t.TempDir(), "chast")
	if err := os.MkdirAll(root, 0o755); err != nil {
		t.Fatal(err)
	}
	write := func(name, body string) {
		t.Helper()
		if err := os.WriteFile(filepath.Join(root, name), []byte(body), 0o755); err != nil {
			t.Fatal(err)
		}
	}
	write("chast-host.exe", "old host")
	write("chast-service.exe", "old service")
	write(release.ManifestName, "old manifest")
	write(release.SignatureName, "old signature")
	write("chast_viewer.exe", "viewer")

	backup, err := snapshotReleaseFixture(root)
	if err != nil || backup == nil {
		t.Fatalf("snapshotServiceBinaries = %v, %v", backup, err)
	}
	if _, err := os.Stat(backup.dir); err != nil {
		t.Fatalf("backup directory: %v", err)
	}

	write("chast-host.exe", "new host")
	write("chast-service.exe", "new service")
	write(release.ManifestName, "new manifest")
	write(release.SignatureName, "new signature")
	if err := backup.restore(); err != nil {
		t.Fatalf("restore: %v", err)
	}
	if body, err := os.ReadFile(filepath.Join(root, "chast-host.exe")); err != nil || string(body) != "old host" {
		t.Fatalf("chast-host.exe = %q, %v", body, err)
	}
	if body, err := os.ReadFile(filepath.Join(root, "chast-service.exe")); err != nil || string(body) != "old service" {
		t.Fatalf("chast-service.exe = %q, %v", body, err)
	}
	if body, err := os.ReadFile(filepath.Join(root, release.ManifestName)); err != nil || string(body) != "old manifest" {
		t.Fatalf("release manifest = %q, %v", body, err)
	}
	if body, err := os.ReadFile(filepath.Join(root, release.SignatureName)); err != nil || string(body) != "old signature" {
		t.Fatalf("release signature = %q, %v", body, err)
	}
	if body, err := os.ReadFile(filepath.Join(root, "chast_viewer.exe")); err != nil || string(body) != "viewer" {
		t.Fatalf("chast_viewer.exe = %q, %v", body, err)
	}
	backup.discard()
	if _, err := os.Stat(backup.dir); !os.IsNotExist(err) {
		t.Fatalf("backup directory survived discard: %v", err)
	}
}

func TestSnapshotServiceBinariesWithoutInstalledTree(t *testing.T) {
	backup, err := snapshotReleaseFixture(filepath.Join(t.TempDir(), "missing"))
	if err != nil || backup == nil || len(backup.absent) != 4 {
		t.Fatalf("missing tree = %v, %v", backup, err)
	}
}

func TestSnapshotServiceBinariesRemovesNewReleaseMetadataOnRollback(t *testing.T) {
	root := filepath.Join(t.TempDir(), "chast")
	if err := os.MkdirAll(root, 0o755); err != nil {
		t.Fatal(err)
	}
	for name, body := range map[string]string{
		"chast-host.exe":    "old host",
		"chast-service.exe": "old service",
	} {
		if err := os.WriteFile(filepath.Join(root, name), []byte(body), 0o755); err != nil {
			t.Fatal(err)
		}
	}

	backup, err := snapshotReleaseFixture(root)
	if err != nil || backup == nil {
		t.Fatalf("snapshotServiceBinaries = %v, %v", backup, err)
	}
	for name, body := range map[string]string{
		release.ManifestName:  "new manifest",
		release.SignatureName: "new signature",
	} {
		if err := os.WriteFile(filepath.Join(root, name), []byte(body), 0o644); err != nil {
			t.Fatal(err)
		}
	}
	if err := backup.restore(); err != nil {
		t.Fatalf("restore: %v", err)
	}
	for _, name := range []string{release.ManifestName, release.SignatureName} {
		if _, err := os.Stat(filepath.Join(root, name)); !os.IsNotExist(err) {
			t.Fatalf("%s survived rollback: %v", name, err)
		}
	}
	if body, err := os.ReadFile(filepath.Join(root, "chast-host.exe")); err != nil || string(body) != "old host" {
		t.Fatalf("chast-host.exe = %q, %v", body, err)
	}
	backup.discard()
}

func TestInstallRestoresBinariesWhenExtractionFails(t *testing.T) {
	stubInstallPreflight(t)
	dir := t.TempDir()
	root := filepath.Join(dir, "chast")
	logPath := filepath.Join(dir, "logs", "install.log")
	if err := os.MkdirAll(root, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(root, "chast-host.exe"), []byte("old host"), 0o755); err != nil {
		t.Fatal(err)
	}

	archive := filepath.Join(dir, "bad.zip")
	out, err := os.Create(archive)
	if err != nil {
		t.Fatal(err)
	}
	zw := zip.NewWriter(out)
	for _, entry := range []struct{ name, body string }{
		{"chast-host.exe", "new host"},
		{"../escaped.txt", "no"},
	} {
		w, err := zw.Create(entry.name)
		if err != nil {
			t.Fatal(err)
		}
		if _, err := w.Write([]byte(entry.body)); err != nil {
			t.Fatal(err)
		}
	}
	if err := zw.Close(); err != nil {
		t.Fatal(err)
	}
	if err := out.Close(); err != nil {
		t.Fatal(err)
	}

	payload := openZip(t, archive)
	err = Install(payload, Options{Root: root, Quiet: true, LogPath: logPath})
	if err == nil {
		t.Fatal("an escaping payload was installed")
	}
	if !strings.Contains(err.Error(), "(log: "+logPath+")") {
		t.Fatalf("install error does not name the log: %v", err)
	}
	logBody, readErr := os.ReadFile(logPath)
	if readErr != nil {
		t.Fatalf("read install log: %v", readErr)
	}
	for _, want := range []string{
		"=== chast install ",
		"preflight: checking install path",
		"preflight passed",
		"error: payload entry \"../escaped.txt\" escapes the install directory",
		logPath,
	} {
		if !strings.Contains(string(logBody), want) {
			t.Fatalf("install log is missing %q:\n%s", want, logBody)
		}
	}
	if body, err := os.ReadFile(filepath.Join(root, "chast-host.exe")); err != nil || string(body) != "old host" {
		t.Fatalf("chast-host.exe = %q, %v", body, err)
	}
	if _, err := os.Stat(filepath.Join(dir, "escaped.txt")); !os.IsNotExist(err) {
		t.Fatalf("escaping entry was written: %v", err)
	}
}

func TestInstallWritesProgressToLogWhileQuiet(t *testing.T) {
	if runtime.GOOS != "windows" {
		t.Skip("successful installation is supported on Windows only")
	}
	stubInstallPreflight(t)
	dir := t.TempDir()
	root := filepath.Join(dir, "chast")
	logPath := filepath.Join(dir, "logs", "install.log")
	archive := filepath.Join(dir, "release.zip")
	makeZip(t, archive, map[string]string{"chast_viewer.exe": "viewer"})
	payload := openZip(t, archive)

	var shown []string
	opts := Options{
		Root:    root,
		Quiet:   true,
		LogPath: logPath,
		Logf: func(format string, args ...any) {
			shown = append(shown, format)
		},
	}
	if err := Install(payload, opts); err != nil {
		t.Fatalf("Install: %v", err)
	}
	if len(shown) != 0 {
		t.Fatalf("--quiet displayed progress: %v", shown)
	}
	logBody, err := os.ReadFile(logPath)
	if err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(string(logBody), "installed "+filepath.Join(root, "chast_viewer.exe")) {
		t.Fatalf("install progress was not written to the log:\n%s", logBody)
	}
	if !strings.Contains(string(logBody), "install completed") {
		t.Fatalf("install completion was not written to the log:\n%s", logBody)
	}
}

func TestInstallLogStaysOutsideTheInstallRoot(t *testing.T) {
	if runtime.GOOS != "windows" {
		t.Skip("successful installation is supported on Windows only")
	}
	stubInstallPreflight(t)
	dir := t.TempDir()
	root := filepath.Join(dir, "chast")
	logPath := filepath.Join(dir, "logs", "install.log")
	archive := filepath.Join(dir, "release.zip")
	makeZip(t, archive, map[string]string{"chast_viewer.exe": "viewer"})
	payload := openZip(t, archive)
	if err := Install(payload, Options{Root: root, Quiet: true, LogPath: logPath}); err != nil {
		t.Fatalf("Install: %v", err)
	}
	if insideInstallRoot(logPath, root) {
		t.Fatalf("log path %s is inside the install root %s", logPath, root)
	}
	if _, err := os.Stat(logPath); err != nil {
		t.Fatalf("log was lost after install: %v", err)
	}
}

func TestInstallWithUnsupportedPlatformWritesTheFinalError(t *testing.T) {
	if runtime.GOOS == "windows" {
		t.Skip("the generic platform reports success on Windows")
	}
	dir := t.TempDir()
	logPath := filepath.Join(dir, "logs", "install.log")
	archive := filepath.Join(dir, "release.zip")
	makeZip(t, archive, map[string]string{"chast_viewer.exe": "viewer"})
	payload := openZip(t, archive)
	err := Install(payload, Options{
		Root:    filepath.Join(dir, "chast"),
		Quiet:   true,
		LogPath: logPath,
	})
	if err == nil {
		t.Fatal("the unsupported platform installed successfully")
	}
	logBody, readErr := os.ReadFile(logPath)
	if readErr != nil {
		t.Fatal(readErr)
	}
	if !strings.Contains(string(logBody), "error: the chast installer supports Windows only") {
		t.Fatalf("final error was not logged:\n%s", logBody)
	}
}

func TestRemoveTreeDeletesRoot(t *testing.T) {
	root := filepath.Join(t.TempDir(), "chast")
	if err := os.MkdirAll(filepath.Join(root, "data"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(root, "data", "x"), []byte("x"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := RemoveTree(root); err != nil {
		t.Fatalf("RemoveTree: %v", err)
	}
	if _, err := os.Stat(root); !os.IsNotExist(err) {
		t.Fatalf("root still exists: %v", err)
	}
}

func writeTestRecoveryRecord(t *testing.T, root string, files, shortcut string) string {
	t.Helper()
	record := map[string]any{"version": 1, "root": root,
		"files":        map[string]any{"directory": files},
		"registration": map[string]any{"shortcut": map[string]any{"directory": shortcut}}}
	encoded, err := json.Marshal(record)
	if err != nil {
		t.Fatal(err)
	}
	file, err := os.CreateTemp(root, recoveryRecordPattern)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := file.Write(encoded); err != nil {
		t.Fatal(err)
	}
	if err := file.Close(); err != nil {
		t.Fatal(err)
	}
	return file.Name()
}

func mkdirWithFile(t *testing.T, dir string) string {
	t.Helper()
	if err := os.MkdirAll(dir, 0o700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(dir, "000000"), []byte("saved"), 0o600); err != nil {
		t.Fatal(err)
	}
	return dir
}

func TestRemoveObsoleteInstallRecovery(t *testing.T) {
	fixture := t.TempDir()
	root := filepath.Join(fixture, "installed")
	filesBackup := mkdirWithFile(t, filepath.Join(root, installBackupPrefix+"files"))
	shortcut := mkdirWithFile(t, filepath.Join(root, installBackupPrefix+"shortcut"))
	orphan := mkdirWithFile(t, filepath.Join(root, installBackupPrefix+"interrupted"))
	// A tampered record must not remove anything but installer backups.
	foreign := mkdirWithFile(t, filepath.Join(fixture, "documents"))
	unrelated := mkdirWithFile(t, filepath.Join(root, "data"))
	records := []string{
		writeTestRecoveryRecord(t, root, filesBackup, shortcut),
		writeTestRecoveryRecord(t, root, "", ""),
	}
	pending := pendingInstallRecovery(root)
	if len(pending) != 2 {
		t.Fatalf("pending records = %v", pending)
	}
	if !hasOrphanedInstallBackups(root) {
		t.Fatal("orphaned backup not detected")
	}
	if err := removeObsoleteInstallRecovery(root, pending); err != nil {
		t.Fatal(err)
	}
	for _, removed := range append([]string{filesBackup, shortcut, orphan}, records...) {
		if _, err := os.Lstat(removed); !os.IsNotExist(err) {
			t.Fatalf("obsolete recovery data kept: %s (%v)", removed, err)
		}
	}
	for _, kept := range []string{foreign, unrelated} {
		if _, err := os.Stat(filepath.Join(kept, "000000")); err != nil {
			t.Fatalf("cleanup removed %s: %v", kept, err)
		}
	}
	if len(pendingInstallRecovery(root)) != 0 || hasOrphanedInstallBackups(root) {
		t.Fatal("recovery data still pending after cleanup")
	}
}

func TestRecoveryCleanupKeepsUnverifiedBackups(t *testing.T) {
	for _, foreignName := range []string{"documents", installBackupPrefix + "other-install"} {
		t.Run(foreignName, func(t *testing.T) {
			fixture := t.TempDir()
			root := filepath.Join(fixture, "installed")
			owned := mkdirWithFile(t, filepath.Join(root, installBackupPrefix+"owned"))
			foreign := mkdirWithFile(t, filepath.Join(fixture, "temp", foreignName))
			record := writeTestRecoveryRecord(t, root, owned, foreign)
			if err := removeObsoleteInstallRecovery(root, []string{record}); err == nil {
				t.Fatal("unverified external backup was silently accepted")
			}
			for _, kept := range []string{filepath.Join(foreign, "000000"), record} {
				if _, err := os.Stat(kept); err != nil {
					t.Fatalf("unverified recovery data removed: %s %v", kept, err)
				}
			}
		})
	}
}

func TestRecoveryCleanupRejectsForeignRecord(t *testing.T) {
	fixture := t.TempDir()
	root := mkdirWithFile(t, filepath.Join(fixture, "installed"))
	other := mkdirWithFile(t, filepath.Join(fixture, "other"))
	foreign := mkdirWithFile(t, filepath.Join(other, installBackupPrefix+"owned"))
	record := writeTestRecoveryRecord(t, other, foreign, "")
	if err := removeObsoleteInstallRecovery(root, []string{record}); err == nil {
		t.Fatal("foreign record accepted")
	}
	if _, err := os.Stat(record); err != nil {
		t.Fatal("foreign recovery record removed")
	}
	if _, err := os.Stat(filepath.Join(foreign, "000000")); err != nil {
		t.Fatal("foreign backup removed")
	}
}

func TestInstallBackupRelocateMovesSavedCopies(t *testing.T) {
	fixture := t.TempDir()
	original := filepath.Join(fixture, "chast.lnk")
	if err := os.WriteFile(original, []byte("old shortcut"), 0o600); err != nil {
		t.Fatal(err)
	}
	temporary := filepath.Join(fixture, "temp")
	if err := os.Mkdir(temporary, 0o700); err != nil {
		t.Fatal(err)
	}
	backup, err := snapshotFilesAt([]string{original}, temporary)
	if err != nil {
		t.Fatal(err)
	}
	root := filepath.Join(fixture, "installed")
	if err := os.Mkdir(root, 0o700); err != nil {
		t.Fatal(err)
	}
	previous := backup.dir
	if err := backup.relocate(root); err != nil {
		t.Fatal(err)
	}
	if filepath.Dir(backup.dir) != root || !strings.HasPrefix(filepath.Base(backup.dir), installBackupPrefix) {
		t.Fatalf("backup not moved below the root: %s", backup.dir)
	}
	if _, err := os.Stat(previous); !os.IsNotExist(err) {
		t.Fatalf("temporary backup kept: %v", err)
	}
	if body, err := os.ReadFile(backup.files[0].saved); err != nil || string(body) != "old shortcut" ||
		filepath.Dir(backup.files[0].saved) != backup.dir {
		t.Fatalf("relocated copy = %q, %v (%s)", body, err, backup.files[0].saved)
	}
	// Nothing was saved for an absent file, so there is nothing to move.
	empty, err := snapshotFiles([]string{filepath.Join(fixture, "missing.lnk")})
	if err != nil {
		t.Fatal(err)
	}
	if err := empty.relocate(root); err != nil || empty.dir != "" {
		t.Fatalf("empty backup relocation = %q, %v", empty.dir, err)
	}
}
