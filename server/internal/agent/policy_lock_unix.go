//go:build !windows

package agent

import (
	"os"
	"syscall"
)

func acquirePolicyStateLock(path string) (func(), error) {
	file, err := os.OpenFile(path+".lock", os.O_CREATE|os.O_RDWR, 0600)
	if err != nil {
		return nil, err
	}
	if err := syscall.Flock(int(file.Fd()), syscall.LOCK_EX|syscall.LOCK_NB); err != nil {
		file.Close()
		return nil, err
	}
	return func() {
		_ = syscall.Flock(int(file.Fd()), syscall.LOCK_UN)
		_ = file.Close()
	}, nil
}

func protectPolicyStateFile(path string) error { return os.Chmod(path, 0600) }

func renamePolicyStateFile(from, to string) error { return os.Rename(from, to) }

// A POSIX rename replaces an open file, so readers never make it fail.
func transientReplaceError(error) bool { return false }
