// Package setup installs a chast release tree from a zip payload, either as a
// plain archive or appended to the installer executable. The installer is
// per-user by default because the viewer updates itself in place; --machine
// switches to Program Files and all-users registration.
package setup

import (
	"archive/zip"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"time"
)

const (
	payloadMagic  = "CHASTPK1"
	payloadSuffix = 16
)

var ErrInstallBusy = errors.New("another install or uninstall is active")

// ErrInstallRecoveryRequired means an external driver operation may have
// committed system state. Keep the installed management tools and backups so
// recovery can finish before an operator removes or replaces those tools.
var ErrInstallRecoveryRequired = errors.New("virtual display recovery is required")

// Payload is an open release archive.
type Payload struct {
	reader *zip.Reader
	closer io.Closer
	Files  int
	Bytes  int64
}

// Options carries the installer and uninstaller settings.
type Options struct {
	Root     string
	AppID    string
	Version  string
	Machine  bool
	Service  bool
	Shortcut bool
	Register bool
	// VirtualDisplay installs the bundled usbmmidd driver during a machine
	// install and uninstalls the chast-owned driver before removing the tree.
	VirtualDisplay      bool
	VirtualDisplayCount int
	// Protocol registers the chast:// URL scheme for the viewer. The scheme
	// is overridable so tests never touch a real chast association.
	Protocol       bool
	ProtocolScheme string
	// SourceFile is the already-verified installer handle. When set, the
	// uninstaller copy is read from it instead of reopening os.Executable(),
	// so a renamed or replaced installer cannot change what gets installed.
	SourceFile *os.File
	Quiet      bool
	Logf       func(format string, args ...any)
	// LogPath receives the same progress and the final error that are shown
	// in the installer. Keeping it outside the install root preserves the
	// evidence when a failed install rolls back or removes files.
	LogPath        string
	AllowDowngrade bool
}

func (o Options) logf(format string, args ...any) {
	if o.Logf != nil {
		o.Logf(format, args...)
	}
}

// OpenPayload opens a release zip. A path that ends with an appended payload
// (a setup executable) is accepted as well.
func OpenPayload(path string) (*Payload, error) {
	file, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	payload, err := OpenPayloadFile(file)
	if err != nil {
		file.Close()
		return nil, fmt.Errorf("open payload %s: %w", path, err)
	}
	payload.closer = file
	return payload, nil
}

// OpenPayloadFile opens the release archive through an existing handle. The
// caller keeps ownership of the handle, so the payload stays bound to the
// bytes that were already verified even if the path is renamed or replaced.
func OpenPayloadFile(file *os.File) (*Payload, error) {
	if payload, err := OpenSelfFile(file); err == nil {
		return payload, nil
	}
	info, err := file.Stat()
	if err != nil {
		return nil, err
	}
	if !info.Mode().IsRegular() {
		return nil, errors.New("the payload is not a regular file")
	}
	reader, err := zip.NewReader(file, info.Size())
	if err != nil {
		return nil, err
	}
	return newPayload(reader, nil)
}

// OpenSelf reads the zip appended by cmd/chast-package. A file without the
// trailer is reported as carrying no payload.
func OpenSelf(path string) (*Payload, error) {
	file, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	payload, err := OpenSelfFile(file)
	if err != nil {
		file.Close()
		return nil, err
	}
	payload.closer = file
	return payload, nil
}

// OpenSelfFile reads the appended payload through an existing handle. The
// caller keeps ownership of the handle.
func OpenSelfFile(file *os.File) (*Payload, error) {
	info, err := file.Stat()
	if err != nil {
		return nil, err
	}
	if info.Size() < payloadSuffix {
		return nil, errors.New("the setup binary carries no payload")
	}
	trailer := make([]byte, payloadSuffix)
	if _, err := file.ReadAt(trailer, info.Size()-payloadSuffix); err != nil {
		return nil, err
	}
	if string(trailer[:8]) != payloadMagic {
		return nil, errors.New("the setup binary carries no payload")
	}
	size := int64(binary.LittleEndian.Uint64(trailer[8:]))
	if size <= 0 || size > info.Size()-payloadSuffix {
		return nil, errors.New("the setup payload is truncated")
	}
	section := io.NewSectionReader(file, info.Size()-payloadSuffix-size, size)
	reader, err := zip.NewReader(section, size)
	if err != nil {
		return nil, fmt.Errorf("open the appended payload: %w", err)
	}
	return newPayload(reader, nil)
}

func newPayload(reader *zip.Reader, closer io.Closer) (*Payload, error) {
	payload := &Payload{reader: reader, closer: closer, Files: len(reader.File)}
	for _, file := range reader.File {
		if !file.FileInfo().IsDir() {
			payload.Bytes += int64(file.UncompressedSize64)
		}
	}
	return payload, nil
}

// Close releases the underlying archive.
func (p *Payload) Close() error {
	if p.closer == nil {
		return nil
	}
	return p.closer.Close()
}

// Entries lists the files in install order.
func (p *Payload) Entries() []string {
	names := make([]string, 0, p.Files)
	for _, file := range p.reader.File {
		if file.FileInfo().IsDir() {
			continue
		}
		names = append(names, file.Name)
	}
	return names
}

// Install extracts the payload into opts.Root and then writes the platform
// registration (uninstall entry, shortcut and optional service).
func Install(payload *Payload, opts Options) error {
	if payload == nil {
		return errors.New("no install payload")
	}
	log, err := openInstallLog(opts, "install")
	if err != nil {
		return err
	}
	defer log.close()
	log.write("version=%s root=%s machine=%t service=%t",
		opts.Version, opts.Root, opts.Machine, opts.Service)
	attachLog(&opts, log)
	root, err := absoluteRoot(opts.Root)
	if err != nil {
		return log.fail(err)
	}
	opts.Root = root
	lock, err := acquireInstallTransactionLock(opts)
	if err != nil {
		return log.fail(err)
	}
	defer lock.close()
	log.write("preflight: checking install path, running processes, restart state and installed version")
	if err := preflightInstall(opts); err != nil {
		return log.fail(err)
	}
	log.write("preflight passed")
	// An earlier install of this root may have stopped after an uncertain
	// driver outcome. Only a successful driver finalization can supersede
	// those records; installing files alone does not resolve device effects.
	pendingRecovery := pendingInstallRecovery(opts.Root)
	pendingBackups := hasOrphanedInstallBackups(opts.Root)
	for _, record := range pendingRecovery {
		opts.logf("warning: an earlier install left the recovery record %s; it is kept until driver finalization succeeds", record)
	}
	restart, err := prepareInstall(opts)
	if err != nil {
		return log.fail(err)
	}
	backup, err := snapshotInstallFiles(payload, opts.Root)
	if err != nil {
		if restart != nil {
			if startErr := restart(); startErr != nil {
				return log.fail(fmt.Errorf("%v (%v)", err, startErr))
			}
		}
		return log.fail(err)
	}
	registration, err := snapshotInstallRegistration(opts)
	if err != nil {
		backup.discard()
		if restart != nil {
			err = errors.Join(err, restart())
		}
		return log.fail(err)
	}
	platformAttempted := false
	rollback := func(cause error) error {
		if platformAttempted && opts.Machine {
			if _, stopErr := prepareInstall(opts); stopErr != nil {
				return fmt.Errorf("%w (cannot stop the service for rollback: %v; backup: %s)", cause, stopErr, backup.dir)
			}
		}
		var restoreErr error
		if platformAttempted {
			restoreErr = registration.restore()
		}
		restoreErr = errors.Join(restoreErr, backup.restore())
		if restoreErr != nil {
			return fmt.Errorf("%w (restoring the previous installation also failed: %v; backup: %s)", cause, restoreErr, backup.dir)
		}
		backup.discard()
		registration.discard()
		if restart != nil {
			if startErr := restart(); startErr != nil {
				cause = fmt.Errorf("%v (%v)", cause, startErr)
			}
		}
		return cause
	}
	if err := extractWithBackup(payload, opts.Root, opts.logf, backup); err != nil {
		return log.fail(rollback(err))
	}
	if err := copySelfWithBackup(opts.Root, opts.SourceFile, backup); err != nil {
		return log.fail(rollback(err))
	}
	finalize, err := preparePlatformFinalization(opts)
	if err != nil {
		return log.fail(rollback(err))
	}
	platformAttempted = true
	if err := platformInstall(opts, payload.Bytes); err != nil {
		return log.fail(rollback(err))
	}
	if restart != nil && !opts.Service {
		if err := restart(); err != nil {
			return log.fail(rollback(err))
		}
	}
	// All file, registration and service steps must finish before invoking a
	// driver command: its durable device effects cannot be undone by restoring
	// the installation tree. An uncertain outcome must keep recovery usable.
	if finalize != nil {
		if err := finalize(); err != nil {
			recoveryPath, saveErr := writeInstallRecovery(opts, log.path, err, backup, registration)
			if saveErr != nil {
				err = errors.Join(err, fmt.Errorf("cannot save recovery metadata: %w", saveErr))
			}
			details := "management programs and registration kept at " + opts.Root
			if recoveryPath != "" {
				details += "; recovery record: " + recoveryPath
			}
			// A fresh install has no previous files to back up.
			if backup.dir != "" {
				details += "; previous files backup: " + backup.dir
			}
			return log.fail(fmt.Errorf("%w: %w; %s", ErrInstallRecoveryRequired, err, details))
		}
	}
	backup.discard()
	registration.discard()
	if len(pendingRecovery) > 0 || hasOrphanedInstallBackups(opts.Root) {
		if finalize == nil && (len(pendingRecovery) > 0 || pendingBackups) {
			// A normal reinstall may replace the management programs, but it
			// cannot prove that an earlier driver operation completed. Keep
			// both mapped and orphaned backups until a driver retry succeeds.
			opts.logf("installed chast %s to %s; earlier virtual display recovery remains pending", opts.Version, opts.Root)
			return log.fail(fmt.Errorf("%w: installed files were updated, but no driver finalization ran; recovery records and previous backups were kept at %s; inspect chast-host --vdisplay status and finish driver recovery", ErrInstallRecoveryRequired, opts.Root))
		}
		// The install itself succeeded; failing it now would misreport its
		// state, so a cleanup problem is only logged.
		if err := removeObsoleteInstallRecovery(opts.Root, pendingRecovery); err != nil {
			opts.logf("warning: could not remove all obsolete install recovery data: %v", err)
		} else {
			opts.logf("removed obsolete install recovery data")
		}
	}
	log.write("install completed")
	opts.logf("installed chast %s to %s", opts.Version, opts.Root)
	opts.logf("install log: %s", log.path)
	return nil
}

// Uninstall removes the platform registration and then the installed tree.
func Uninstall(opts Options) error {
	log, err := openInstallLog(opts, "uninstall")
	if err != nil {
		return err
	}
	defer log.close()
	log.write("uninstall root=%s machine=%t", opts.Root, opts.Machine)
	attachLog(&opts, log)
	root, err := absoluteRoot(opts.Root)
	if err != nil {
		return log.fail(err)
	}
	opts.Root = root
	lock, err := acquireInstallTransactionLock(opts)
	if err != nil {
		return log.fail(err)
	}
	defer lock.close()
	log.write("preflight: checking uninstall path and service state")
	if err := preflightUninstall(opts); err != nil {
		return log.fail(err)
	}
	log.write("preflight passed")
	if err := platformUninstall(opts); err != nil {
		return log.fail(err)
	}
	if err := finishUninstall(opts.Root, lock); err != nil {
		return log.fail(err)
	}
	log.write("uninstall completed")
	opts.logf("removed %s", opts.Root)
	opts.logf("uninstall log: %s", log.path)
	return nil
}

type installLog struct {
	file *os.File
	path string
}

func openInstallLog(opts Options, operation string) (*installLog, error) {
	path := strings.TrimSpace(opts.LogPath)
	if path == "" {
		var err error
		path, err = defaultLogPath(opts, operation)
		if err != nil {
			return nil, fmt.Errorf("resolve the installer log path: %w", err)
		}
	}
	absolute, err := filepath.Abs(path)
	if err != nil {
		return nil, fmt.Errorf("resolve the installer log path %s: %w", path, err)
	}
	path = absolute
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		return nil, fmt.Errorf("create the installer log directory: %w", err)
	}
	file, err := os.OpenFile(path, os.O_WRONLY|os.O_CREATE|os.O_APPEND, 0o644)
	if err != nil {
		return nil, fmt.Errorf("open the installer log %s: %w", path, err)
	}
	log := &installLog{file: file, path: path}
	log.write("=== chast %s %s ===", operation, time.Now().Format(time.RFC3339))
	log.write("log=%s", path)
	return log, nil
}

func logFileName(operation string) string {
	return fmt.Sprintf("%s-%s.log", operation,
		time.Now().Format("20060102-150405.000000000"))
}

func attachLog(opts *Options, log *installLog) {
	notify := opts.Logf
	opts.Logf = func(format string, args ...any) {
		log.write(format, args...)
		if !opts.Quiet && notify != nil {
			notify(format, args...)
		}
	}
}

func (l *installLog) write(format string, args ...any) {
	if l.file == nil {
		return
	}
	fmt.Fprintf(l.file, format+"\n", args...)
}

func (l *installLog) fail(err error) error {
	if err == nil {
		return nil
	}
	l.write("error: %v", err)
	if l.path == "" {
		return err
	}
	return fmt.Errorf("%w (log: %s)", err, l.path)
}

func (l *installLog) close() {
	if l.file != nil {
		_ = l.file.Close()
	}
}

// installBackup keeps the previous service binaries so a failed install can
// put them back before the service is started again.
type installBackup struct {
	dir     string
	files   []backupFile
	absent  []string
	dirs    []string
	changed map[string]bool
}

type backupFile struct {
	original string
	saved    string
	mode     os.FileMode
}

func snapshotInstallFiles(payload *Payload, root string) (*installBackup, error) {
	paths := []string{filepath.Join(root, "chast-setup.exe")}
	directoryPaths := []string{root}
	for _, file := range payload.reader.File {
		name := filepath.FromSlash(strings.TrimSuffix(file.Name, "/"))
		if name == "" {
			continue
		}
		if !filepath.IsLocal(name) {
			return nil, fmt.Errorf("payload entry %q escapes the install directory", file.Name)
		}
		if file.Mode()&os.ModeSymlink != 0 {
			return nil, fmt.Errorf("payload entry %q is a link", file.Name)
		}
		if !file.FileInfo().IsDir() {
			paths = append(paths, filepath.Join(root, name))
			directoryPaths = append(directoryPaths, filepath.Dir(filepath.Join(root, name)))
		} else {
			directoryPaths = append(directoryPaths, filepath.Join(root, name))
		}
	}
	directories := map[string]bool{}
	for _, directory := range directoryPaths {
		for parent := directory; insideInstallRoot(parent, root); parent = filepath.Dir(parent) {
			if info, err := os.Lstat(parent); errors.Is(err, os.ErrNotExist) {
				directories[parent] = true
			} else if err != nil {
				return nil, err
			} else if !info.IsDir() || info.Mode()&os.ModeSymlink != 0 {
				return nil, fmt.Errorf("install directory %s is not a plain directory", parent)
			}
			if samePath(parent, root) {
				break
			}
		}
	}
	backup, err := snapshotFilesAt(paths, root)
	if err != nil {
		return nil, err
	}
	backup.changed = map[string]bool{}
	for directory := range directories {
		backup.dirs = append(backup.dirs, directory)
	}
	sort.Slice(backup.dirs, func(left, right int) bool { return len(backup.dirs[left]) > len(backup.dirs[right]) })
	return backup, nil
}

func insideInstallRoot(path, root string) bool {
	relative, err := filepath.Rel(root, path)
	return err == nil && (relative == "." || filepath.IsLocal(relative))
}

func snapshotFiles(paths []string) (*installBackup, error) {
	return snapshotFilesAt(paths, "")
}

func snapshotFilesAt(paths []string, parent string) (*installBackup, error) {
	backup := &installBackup{}
	seen := map[string]bool{}
	for _, original := range paths {
		key := strings.ToLower(filepath.Clean(original))
		if seen[key] {
			continue
		}
		seen[key] = true
		info, err := os.Lstat(original)
		if errors.Is(err, os.ErrNotExist) {
			backup.absent = append(backup.absent, original)
			continue
		}
		if err != nil {
			backup.discard()
			return nil, fmt.Errorf("snapshot %s: %w", original, err)
		}
		if !info.Mode().IsRegular() {
			backup.discard()
			return nil, fmt.Errorf("install target %s is not a regular file", original)
		}
		if backup.dir == "" {
			dir, err := os.MkdirTemp(parent, installBackupPrefix)
			if err != nil {
				return nil, fmt.Errorf("create the install backup: %w", err)
			}
			backup.dir = dir
		}
		saved := filepath.Join(backup.dir, fmt.Sprintf("%06d", len(backup.files)))
		if err := copyFile(original, saved); err != nil {
			backup.discard()
			return nil, fmt.Errorf("snapshot %s: %w", original, err)
		}
		backup.files = append(backup.files, backupFile{original: original, saved: saved, mode: info.Mode().Perm()})
	}
	return backup, nil
}

func (b *installBackup) restore() error {
	if b == nil {
		return nil
	}
	var firstErr error
	for _, file := range b.files {
		if b.changed != nil && !b.changed[strings.ToLower(filepath.Clean(file.original))] {
			continue
		}
		source, err := os.Open(file.saved)
		if err == nil {
			err = replaceFile(file.original, source, file.mode, nil)
			source.Close()
		}
		if err != nil && firstErr == nil {
			firstErr = fmt.Errorf("restore %s: %w", file.original, err)
		}
	}
	for _, path := range b.absent {
		if b.changed != nil && !b.changed[strings.ToLower(filepath.Clean(path))] {
			continue
		}
		if err := os.Remove(path); err != nil && !errors.Is(err, os.ErrNotExist) && firstErr == nil {
			firstErr = fmt.Errorf("remove newly installed %s: %w", path, err)
		}
	}
	for _, directory := range b.dirs {
		if err := os.Remove(directory); err != nil && !errors.Is(err, os.ErrNotExist) && firstErr == nil {
			firstErr = fmt.Errorf("remove newly created directory %s: %w", directory, err)
		}
	}
	return firstErr
}

func (b *installBackup) discard() {
	if b != nil && b.dir != "" {
		_ = os.RemoveAll(b.dir)
	}
}

func copyFile(src, dst string) error {
	in, err := os.Open(src)
	if err != nil {
		return err
	}
	defer in.Close()
	out, err := os.OpenFile(dst, os.O_WRONLY|os.O_CREATE|os.O_TRUNC, 0o755)
	if err != nil {
		return err
	}
	if _, err := io.Copy(out, in); err != nil {
		out.Close()
		return err
	}
	return out.Close()
}

// absoluteRoot canonicalizes the install directory so the registration, the
// uninstaller's own location and the cleanup all refer to the same path.
func absoluteRoot(root string) (string, error) {
	if strings.TrimSpace(root) == "" {
		return "", errors.New("install directory is empty")
	}
	root = filepath.Clean(root)
	if !filepath.IsAbs(root) {
		abs, err := filepath.Abs(root)
		if err != nil {
			return "", fmt.Errorf("resolve %s: %w", root, err)
		}
		root = abs
	}
	return root, nil
}

// RemoveTree deletes the installed files. User settings and logs live outside
// the install root and are kept.
func RemoveTree(root string) error {
	root, err := safeRoot(root)
	if err != nil {
		return err
	}
	if err := os.RemoveAll(root); err != nil {
		return fmt.Errorf("remove %s: %w (a running program may still hold files)", root, err)
	}
	return nil
}

// safeRoot rejects paths whose removal would escape an install directory.
func safeRoot(root string) (string, error) {
	root = filepath.Clean(root)
	if root == "" || root == "." || root == string(filepath.Separator) ||
		filepath.VolumeName(root) == root ||
		root == filepath.VolumeName(root)+string(filepath.Separator) ||
		root == ".." || strings.HasPrefix(root, ".."+string(filepath.Separator)) {
		return "", fmt.Errorf("refusing to remove %q", root)
	}
	return root, nil
}

// AppendPayload copies stub to output and appends the zip plus a trailer that
// OpenSelf understands.
func AppendPayload(stub, payload, output string) error {
	in, err := os.Open(stub)
	if err != nil {
		return fmt.Errorf("open the setup stub: %w", err)
	}
	defer in.Close()
	archive, err := os.Open(payload)
	if err != nil {
		return fmt.Errorf("open the payload: %w", err)
	}
	defer archive.Close()
	info, err := archive.Stat()
	if err != nil {
		return err
	}
	if !info.Mode().IsRegular() || info.Size() <= 0 {
		return errors.New("the payload is not a regular file")
	}
	out, err := os.OpenFile(output, os.O_WRONLY|os.O_CREATE|os.O_TRUNC, 0o755)
	if err != nil {
		return fmt.Errorf("create %s: %w", output, err)
	}
	defer out.Close()
	if _, err := io.Copy(out, in); err != nil {
		return fmt.Errorf("copy the setup stub: %w", err)
	}
	if _, err := io.Copy(out, archive); err != nil {
		return fmt.Errorf("append the payload: %w", err)
	}
	trailer := make([]byte, payloadSuffix)
	copy(trailer, payloadMagic)
	binary.LittleEndian.PutUint64(trailer[8:], uint64(info.Size()))
	if _, err := out.Write(trailer); err != nil {
		return fmt.Errorf("write the payload trailer: %w", err)
	}
	return out.Close()
}

func extract(payload *Payload, root string, logf func(string, ...any)) error {
	return extractWithBackup(payload, root, logf, nil)
}

func extractWithBackup(payload *Payload, root string, logf func(string, ...any), backup *installBackup) error {
	if err := os.MkdirAll(root, 0o755); err != nil {
		return fmt.Errorf("create %s: %w", root, err)
	}
	for _, file := range payload.reader.File {
		name := strings.TrimSuffix(file.Name, "/")
		if name == "" {
			continue
		}
		local := filepath.FromSlash(name)
		if !filepath.IsLocal(local) {
			return fmt.Errorf("payload entry %q escapes the install directory", file.Name)
		}
		if file.Mode()&os.ModeSymlink != 0 {
			return fmt.Errorf("payload entry %q is a link", file.Name)
		}
		dst := filepath.Join(root, local)
		if file.FileInfo().IsDir() {
			if err := os.MkdirAll(dst, 0o755); err != nil {
				return fmt.Errorf("create %s: %w", dst, err)
			}
			continue
		}
		if err := os.MkdirAll(filepath.Dir(dst), 0o755); err != nil {
			return fmt.Errorf("create %s: %w", filepath.Dir(dst), err)
		}
		if err := writeEntryWithBackup(file, dst, backup); err != nil {
			return err
		}
		logf("installed %s", dst)
	}
	return nil
}

// writeEntry stages the file next to its target and swaps it in so a failed
// copy never truncates the installed program.
func writeEntry(file *zip.File, dst string) error {
	return writeEntryWithBackup(file, dst, nil)
}

func writeEntryWithBackup(file *zip.File, dst string, backup *installBackup) error {
	perm := file.Mode().Perm()
	if perm == 0 {
		perm = 0o644
	}
	src, err := file.Open()
	if err != nil {
		return fmt.Errorf("read %s: %w", file.Name, err)
	}
	defer src.Close()
	return replaceFile(dst, src, perm, backup)
}

func replaceFile(dst string, src io.Reader, perm os.FileMode, backup *installBackup) error {
	out, err := os.CreateTemp(filepath.Dir(dst), ".chast-install-*")
	if err != nil {
		return fmt.Errorf("stage %s: %w", dst, err)
	}
	tmp := out.Name()
	defer os.Remove(tmp)
	if err := out.Chmod(perm); err != nil {
		out.Close()
		return err
	}
	if _, err := io.Copy(out, src); err != nil {
		out.Close()
		os.Remove(tmp)
		return fmt.Errorf("write %s: %w", dst, err)
	}
	if err := out.Close(); err != nil {
		os.Remove(tmp)
		return fmt.Errorf("write %s: %w", dst, err)
	}
	if err := os.Remove(dst); err != nil && !os.IsNotExist(err) {
		os.Remove(tmp)
		return fmt.Errorf("replace %s: %w (close the running program and retry)", dst, err)
	}
	if backup != nil && backup.changed != nil {
		backup.changed[strings.ToLower(filepath.Clean(dst))] = true
	}
	if err := os.Rename(tmp, dst); err != nil {
		os.Remove(tmp)
		return fmt.Errorf("replace %s: %w", dst, err)
	}
	return nil
}

// copySelf keeps the uninstaller inside the install root so the Add or Remove
// Programs entry does not depend on where the setup file was downloaded.
func copySelf(root string, source *os.File) error {
	return copySelfWithBackup(root, source, nil)
}

func copySelfWithBackup(root string, source *os.File, backup *installBackup) error {
	self, err := os.Executable()
	if err != nil {
		return fmt.Errorf("locate the installer: %w", err)
	}
	dst := filepath.Join(root, "chast-setup.exe")
	if samePath(self, dst) {
		return nil
	}
	var src io.Reader
	if source != nil {
		info, err := source.Stat()
		if err != nil {
			return fmt.Errorf("read the installer: %w", err)
		}
		if !info.Mode().IsRegular() {
			return errors.New("the installer is not a regular file")
		}
		// ReadAt-based section readers share no offset, so the payload can
		// still be extracted from this handle concurrently.
		src = io.NewSectionReader(source, 0, info.Size())
	} else {
		file, err := os.Open(self)
		if err != nil {
			return fmt.Errorf("read the installer: %w", err)
		}
		defer file.Close()
		src = file
	}
	return replaceFile(dst, src, 0o755, backup)
}

func samePath(a, b string) bool {
	absA, errA := filepath.Abs(a)
	absB, errB := filepath.Abs(b)
	if errA != nil || errB != nil {
		return filepath.Clean(a) == filepath.Clean(b)
	}
	return strings.EqualFold(filepath.Clean(absA), filepath.Clean(absB))
}
