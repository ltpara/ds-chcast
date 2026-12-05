package setup

import (
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"runtime"
	"strings"
)

const (
	recoveryRecordPattern = ".chast-install-recovery-*.json"
	installBackupPrefix   = ".chast-install-backup-"
)

// The backup file names are numeric. Preserve their original-path mapping and
// the registration snapshot before an uncertain driver outcome ends this
// process; otherwise retaining the bytes alone would not support recovery.
func writeInstallRecovery(opts Options, logPath string, cause error, files *installBackup, registration *installRegistrationBackup) (string, error) {
	// The registration snapshot (the previous Start Menu shortcut) is taken
	// in %TEMP%, which Storage Sense may empty. Move it next to the record
	// before the record refers to it. On failure the record keeps the old
	// paths and the error is reported with the record.
	relocateErr := registration.relocate(opts.Root)
	if relocateErr != nil {
		relocateErr = fmt.Errorf("move the registration backup into %s: %w", opts.Root, relocateErr)
	}
	record := map[string]any{
		"version": 1, "root": opts.Root, "app_id": opts.AppID, "release_version": opts.Version,
		"machine": opts.Machine, "service": opts.Service, "virtual_display_count": opts.VirtualDisplayCount,
		"error": cause.Error(), "log": logPath, "files": files.recoveryRecord(),
		"registration": registration.recoveryRecord(),
	}
	encoded, err := json.MarshalIndent(record, "", "  ")
	if err != nil {
		return "", err
	}
	file, err := os.CreateTemp(opts.Root, recoveryRecordPattern)
	if err != nil {
		return "", errors.Join(err, relocateErr)
	}
	path := file.Name()
	if _, err := file.Write(encoded); err != nil {
		file.Close()
		return path, errors.Join(fmt.Errorf("write %s: %w", path, err), relocateErr)
	}
	if err := file.Sync(); err != nil {
		file.Close()
		return path, errors.Join(fmt.Errorf("sync %s: %w", path, err), relocateErr)
	}
	return path, errors.Join(file.Close(), relocateErr)
}

// relocate moves the saved copies into a new backup directory below parent,
// so they outlive this process together with a recovery record there.
func (backup *installBackup) relocate(parent string) error {
	if backup == nil || backup.dir == "" || samePath(filepath.Dir(backup.dir), parent) {
		return nil
	}
	dir, err := os.MkdirTemp(parent, installBackupPrefix)
	if err != nil {
		return err
	}
	saved := make([]string, len(backup.files))
	for index, file := range backup.files {
		saved[index] = filepath.Join(dir, filepath.Base(file.saved))
		if err := copyFileSynced(file.saved, saved[index]); err != nil {
			os.RemoveAll(dir)
			return err
		}
	}
	previous := backup.dir
	backup.dir = dir
	for index := range backup.files {
		backup.files[index].saved = saved[index]
	}
	_ = os.RemoveAll(previous)
	return nil
}

func copyFileSynced(source, target string) error {
	if err := copyFile(source, target); err != nil {
		return err
	}
	file, err := os.OpenFile(target, os.O_RDWR, 0)
	if err != nil {
		return err
	}
	return errors.Join(file.Sync(), file.Close())
}

// pendingInstallRecovery lists the recovery records that earlier installs of
// root left after an uncertain driver outcome.
func pendingInstallRecovery(root string) []string {
	matches, err := filepath.Glob(filepath.Join(root, recoveryRecordPattern))
	if err != nil {
		return nil
	}
	var records []string
	for _, match := range matches {
		if info, err := os.Lstat(match); err == nil && info.Mode().IsRegular() {
			records = append(records, match)
		}
	}
	return records
}

func hasOrphanedInstallBackups(root string) bool {
	matches, err := filepath.Glob(filepath.Join(root, installBackupPrefix+"*"))
	return err == nil && len(matches) > 0
}

// removeObsoleteInstallRecovery runs only after an install of root completed,
// including any driver step. The tree, registration and driver then reflect
// that install, so the earlier records, the previous-version backups they
// preserved and backups orphaned by an interrupted install no longer describe
// a state to recover to. Only plain backup directories directly below this
// installation root are removed. Unverified legacy external backups and
// their records are kept: a name prefix is not proof of ownership.
func removeObsoleteInstallRecovery(root string, records []string) error {
	root, err := filepath.Abs(root)
	if err != nil {
		return err
	}
	resolvedRoot, err := filepath.EvalSymlinks(root)
	if err != nil {
		return err
	}
	var result error
	directories := map[string]bool{}
	removableRecords := []string{}
	for _, record := range records {
		if err := validateRecoveryRecord(root, record); err != nil {
			result = errors.Join(result, err)
			continue
		}
		referenced, err := recoveryBackupDirectories(record)
		if err != nil {
			result = errors.Join(result, fmt.Errorf("read %s: %w", record, err))
			continue
		}
		verified := true
		for _, dir := range referenced {
			if err := validateOwnedBackup(root, resolvedRoot, dir); err != nil {
				result = errors.Join(result, err)
				verified = false
				continue
			}
			directories[dir] = true
		}
		if verified {
			removableRecords = append(removableRecords, record)
		}
	}
	if orphaned, err := filepath.Glob(filepath.Join(root, installBackupPrefix+"*")); err == nil {
		for _, dir := range orphaned {
			directories[dir] = true
		}
	}
	for dir := range directories {
		if err := validateOwnedBackup(root, resolvedRoot, dir); err != nil {
			result = errors.Join(result, err)
			continue
		}
		info, err := os.Lstat(dir)
		if errors.Is(err, os.ErrNotExist) {
			continue
		}
		if err != nil {
			result = errors.Join(result, err)
			continue
		}
		if !info.IsDir() || info.Mode()&(os.ModeSymlink|os.ModeIrregular) != 0 {
			result = errors.Join(result, fmt.Errorf("kept %s: not a plain directory", dir))
			continue
		}
		if err := os.RemoveAll(dir); err != nil {
			result = errors.Join(result, err)
		}
	}
	// Keep the recovery mapping if any cleanup failed; the caller can retry
	// safely and diagnose retained external backups with their original paths.
	if result != nil {
		return result
	}
	for _, record := range removableRecords {
		if err := os.Remove(record); err != nil && !errors.Is(err, os.ErrNotExist) {
			result = errors.Join(result, err)
		}
	}
	return result
}

func validateOwnedBackup(root, resolvedRoot, dir string) error {
	if !filepath.IsAbs(dir) || !strings.HasPrefix(filepath.Base(dir), installBackupPrefix) ||
		!sameRecoveryPath(filepath.Dir(filepath.Clean(dir)), root) {
		return fmt.Errorf("kept %s: backup ownership is not verified for %s", dir, root)
	}
	parent, err := filepath.EvalSymlinks(filepath.Dir(dir))
	if err != nil || !sameRecoveryPath(parent, resolvedRoot) {
		return fmt.Errorf("kept %s: backup parent is outside the installation root", dir)
	}
	return nil
}

func validateRecoveryRecord(root, path string) error {
	if !filepath.IsAbs(path) || !sameRecoveryPath(filepath.Dir(filepath.Clean(path)), root) ||
		!strings.HasPrefix(filepath.Base(path), ".chast-install-recovery-") || !strings.HasSuffix(path, ".json") {
		return fmt.Errorf("kept %s: recovery record is outside the installation root", path)
	}
	info, err := os.Lstat(path)
	if err != nil {
		return err
	}
	if !info.Mode().IsRegular() {
		return fmt.Errorf("kept %s: recovery record is not a plain file", path)
	}
	encoded, err := os.ReadFile(path)
	if err != nil {
		return err
	}
	var record struct {
		Version int    `json:"version"`
		Root    string `json:"root"`
	}
	if err := json.Unmarshal(encoded, &record); err != nil {
		return err
	}
	if record.Version != 1 || strings.TrimSpace(record.Root) == "" || !sameRecoveryPath(record.Root, root) {
		return fmt.Errorf("kept %s: recovery record does not belong to this installation", path)
	}
	return nil
}

func sameRecoveryPath(a, b string) bool {
	absA, errA := filepath.Abs(a)
	absB, errB := filepath.Abs(b)
	if errA != nil || errB != nil {
		return false
	}
	if runtime.GOOS == "windows" {
		return strings.EqualFold(filepath.Clean(absA), filepath.Clean(absB))
	}
	return filepath.Clean(absA) == filepath.Clean(absB)
}

type recoveryBackupReference struct {
	Directory string `json:"directory"`
}

// recoveryBackupDirectories returns the file and shortcut backup directories
// that a recovery record refers to.
func recoveryBackupDirectories(path string) ([]string, error) {
	encoded, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	var record struct {
		Files        *recoveryBackupReference `json:"files"`
		Registration *struct {
			Shortcut *recoveryBackupReference `json:"shortcut"`
		} `json:"registration"`
	}
	if err := json.Unmarshal(encoded, &record); err != nil {
		return nil, err
	}
	var directories []string
	if record.Files != nil && record.Files.Directory != "" {
		directories = append(directories, record.Files.Directory)
	}
	if record.Registration != nil && record.Registration.Shortcut != nil && record.Registration.Shortcut.Directory != "" {
		directories = append(directories, record.Registration.Shortcut.Directory)
	}
	return directories, nil
}

func (backup *installBackup) recoveryRecord() any {
	if backup == nil {
		return nil
	}
	files := make([]any, 0, len(backup.files))
	for _, file := range backup.files {
		files = append(files, map[string]any{"original": file.original, "saved": file.saved, "mode": uint32(file.mode)})
	}
	return map[string]any{
		"directory": backup.dir, "files": files, "absent": backup.absent,
		"new_directories": backup.dirs, "changed": backup.changed,
	}
}
