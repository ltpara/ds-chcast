//go:build !windows

package setup

import (
	"errors"
	"os"
	"path/filepath"
)

// DefaultRoot returns the per-user or machine-wide install directory.
func DefaultRoot(machine bool) (string, error) {
	if machine {
		return "/opt/chast", nil
	}
	home, err := os.UserHomeDir()
	if err != nil {
		return "", err
	}
	return filepath.Join(home, ".local", "share", "chast"), nil
}

// IsElevated reports whether the current process holds an elevated token.
func IsElevated() bool {
	return os.Geteuid() == 0
}

func preflightInstall(opts Options) error {
	return nil
}

func preflightUninstall(opts Options) error {
	return nil
}

func prepareInstall(opts Options) (func() error, error) {
	return nil, nil
}

type installRegistrationBackup struct{}

func snapshotInstallRegistration(opts Options) (*installRegistrationBackup, error) {
	return &installRegistrationBackup{}, nil
}

func (backup *installRegistrationBackup) restore() error { return nil }

func (backup *installRegistrationBackup) discard() {}

func (backup *installRegistrationBackup) recoveryRecord() any { return nil }

func (backup *installRegistrationBackup) relocate(root string) error { return nil }

func preparePlatformFinalization(opts Options) (func() error, error) { return nil, nil }

func platformInstall(opts Options, payloadBytes int64) error {
	return errors.New("the chast installer supports Windows only")
}

func platformUninstall(opts Options) error {
	return errors.New("the chast uninstaller supports Windows only")
}

type installLock struct{}

func acquireInstallLock(root string, machine bool) (*installLock, error) { return &installLock{}, nil }

func acquireInstallTransactionLock(opts Options) (*installLock, error) {
	return acquireInstallLock(opts.Root, opts.Machine)
}

func (lock *installLock) close() {}

func finishUninstall(root string, lock *installLock) error {
	return RemoveTree(root)
}

func defaultLogPath(opts Options, operation string) (string, error) {
	base, err := os.UserCacheDir()
	if err != nil {
		return "", err
	}
	return filepath.Join(base, "chast", "logs", logFileName(operation)), nil
}
