package setup

import (
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"syscall"
	"time"
	"unsafe"

	"golang.org/x/sys/windows"
)

type installLock struct {
	handle       windows.Handle
	registration *installLock
}

// installLockDirectory returns the directory that holds one scope's lock
// files. Tests replace it so they never take, or wait for, a real install's
// locks.
var installLockDirectory = defaultInstallLockDirectory

// Locks are exclusive (share mode 0), delete-on-close files rather than named
// kernel objects. Any local user can pre-create a fixed Global\ mutex name and
// so block every install; these files live where only the scope's legitimate
// installers can create entries:
//   - machine: directly in Program Files, where only SYSTEM, Administrators
//     and TrustedInstaller can create files;
//   - per user: in the user's own LocalAppData\chast\install-locks.
//
// The open handle is the lock: Windows closes it, and deletes the file, when
// the owning process exits, and an inherited duplicate keeps it held.
func defaultInstallLockDirectory(machine bool) (string, error) {
	if machine {
		dir, err := knownFolder(windows.FOLDERID_ProgramFiles, "Program Files")
		if err != nil {
			return "", err
		}
		if err := plainLockDirectory(dir); err != nil {
			return "", err
		}
		// Refuse rather than trust a Program Files that another account can
		// write: that account could pre-create or replace the lock files.
		if err := trustedWriterACL(dir); err != nil {
			return "", fmt.Errorf("refusing the install lock directory %s: %w; restore its default permissions", dir, err)
		}
		return dir, nil
	}
	base, err := knownFolder(windows.FOLDERID_LocalAppData, "LocalAppData")
	if err != nil {
		return "", err
	}
	dir := filepath.Join(base, "chast", "install-locks")
	if err := os.MkdirAll(filepath.Dir(dir), 0o700); err != nil {
		return "", fmt.Errorf("create the install lock directory %s: %w", dir, err)
	}
	if err := createPrivateDirectory(dir); err != nil {
		return "", err
	}
	// Anyone able to write this user's LocalAppData can already modify the
	// default per-user installation, so only a redirecting link is refused.
	if err := plainLockDirectory(dir); err != nil {
		return "", err
	}
	return dir, nil
}

// createPrivateDirectory creates dir, if missing, with a protected DACL for
// SYSTEM, Administrators and the current user only.
func createPrivateDirectory(dir string) error {
	user, err := windows.GetCurrentProcessToken().GetTokenUser()
	if err != nil {
		return err
	}
	descriptor, err := windows.SecurityDescriptorFromString(
		"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;" + user.User.Sid.String() + ")")
	if err != nil {
		return err
	}
	attributes := windows.SecurityAttributes{SecurityDescriptor: descriptor}
	attributes.Length = uint32(unsafe.Sizeof(attributes))
	encoded, err := windows.UTF16PtrFromString(dir)
	if err != nil {
		return err
	}
	if err := windows.CreateDirectory(encoded, &attributes); err != nil && !errors.Is(err, windows.ERROR_ALREADY_EXISTS) {
		return fmt.Errorf("create the install lock directory %s: %w", dir, err)
	}
	return nil
}

// plainLockDirectory refuses a junction or symbolic link, which could send
// the lock files to a directory other installers do not use.
func plainLockDirectory(dir string) error {
	info, err := os.Lstat(dir)
	if err != nil {
		return fmt.Errorf("inspect the install lock directory %s: %w", dir, err)
	}
	if !info.IsDir() || info.Mode()&(os.ModeSymlink|os.ModeIrregular) != 0 {
		return fmt.Errorf("install lock directory %s is not a plain directory", dir)
	}
	return nil
}

func acquireInstallLock(root string, machine bool) (*installLock, error) {
	canonical, err := canonicalInstallRoot(root)
	if err != nil {
		return nil, err
	}
	digest := sha256.Sum256([]byte(canonical))
	return acquireScopedInstallLock(machine, ".chast-install-root-"+hex.EncodeToString(digest[:])+".lock", root)
}

// Install roots are independent, but the uninstall entries, URL associations,
// Start Menu shortcut and machine service are shared within a registry scope.
// Uninstall always touches these resources, even when its option flags are off.
func acquireInstallTransactionLock(opts Options) (*installLock, error) {
	lock, err := acquireInstallLock(opts.Root, opts.Machine)
	if err != nil {
		return nil, err
	}
	scope := "machine"
	if !opts.Machine {
		scope = "per-user"
	}
	lock.registration, err = acquireScopedInstallLock(opts.Machine, ".chast-install-registration.lock", scope+" registration")
	if err != nil {
		lock.close()
		return nil, err
	}
	return lock, nil
}

func acquireScopedInstallLock(machine bool, name, label string) (*installLock, error) {
	dir, err := installLockDirectory(machine)
	if err != nil {
		if machine && !probeElevation() {
			return nil, fmt.Errorf("installing for all users requires an elevated prompt: %w", err)
		}
		return nil, fmt.Errorf("install lock for %s: %w", label, err)
	}
	path := filepath.Join(dir, name)
	encoded, err := windows.UTF16PtrFromString(path)
	if err != nil {
		return nil, err
	}
	for attempt := 0; ; attempt++ {
		// Share mode 0 makes every other open fail while this handle exists.
		// FILE_FLAG_OPEN_REPARSE_POINT never follows a planted link.
		handle, err := windows.CreateFile(encoded, windows.DELETE|windows.FILE_READ_ATTRIBUTES, 0, nil, windows.OPEN_ALWAYS,
			windows.FILE_ATTRIBUTE_HIDDEN|windows.FILE_ATTRIBUTE_TEMPORARY|windows.FILE_FLAG_DELETE_ON_CLOSE|
				windows.FILE_FLAG_OPEN_REPARSE_POINT, 0)
		if err == nil {
			var info windows.ByHandleFileInformation
			if err := windows.GetFileInformationByHandle(handle, &info); err != nil {
				windows.CloseHandle(handle)
				return nil, fmt.Errorf("inspect install lock %s: %w", path, err)
			}
			if info.FileAttributes&(windows.FILE_ATTRIBUTE_DIRECTORY|windows.FILE_ATTRIBUTE_REPARSE_POINT) != 0 {
				windows.CloseHandle(handle)
				return nil, fmt.Errorf("install lock %s is not a regular file", path)
			}
			return &installLock{handle: handle}, nil
		}
		if errors.Is(err, windows.ERROR_SHARING_VIOLATION) {
			return nil, fmt.Errorf("%w for %s", ErrInstallBusy, label)
		}
		// A lock that its owner just closed is briefly delete-pending, which
		// CreateFile reports as access denied. Retry before reporting it.
		if errors.Is(err, windows.ERROR_ACCESS_DENIED) && attempt < 10 {
			time.Sleep(20 * time.Millisecond)
			continue
		}
		if machine && errors.Is(err, windows.ERROR_ACCESS_DENIED) && !probeElevation() {
			return nil, fmt.Errorf("installing for all users requires an elevated prompt (cannot create %s: %w)", path, err)
		}
		return nil, fmt.Errorf("create install lock for %s at %s: %w", label, path, err)
	}
}

func canonicalInstallRoot(root string) (string, error) {
	absolute, err := absoluteRoot(root)
	if err != nil {
		return "", err
	}
	ancestor := absolute
	var missing []string
	for {
		encoded, err := windows.UTF16PtrFromString(ancestor)
		if err != nil {
			return "", err
		}
		handle, err := windows.CreateFile(encoded, windows.FILE_READ_ATTRIBUTES,
			windows.FILE_SHARE_READ|windows.FILE_SHARE_WRITE|windows.FILE_SHARE_DELETE, nil,
			windows.OPEN_EXISTING, windows.FILE_FLAG_BACKUP_SEMANTICS, 0)
		if err == nil {
			var info windows.ByHandleFileInformation
			infoErr := windows.GetFileInformationByHandle(handle, &info)
			canonical, pathErr := finalInstallPath(handle)
			windows.CloseHandle(handle)
			if infoErr != nil {
				return "", infoErr
			}
			if pathErr != nil {
				return "", pathErr
			}
			if info.FileAttributes&windows.FILE_ATTRIBUTE_DIRECTORY == 0 {
				return "", fmt.Errorf("install ancestor %s is not a directory", ancestor)
			}
			for index := len(missing) - 1; index >= 0; index-- {
				canonical = filepath.Join(canonical, missing[index])
			}
			return strings.ToLower(filepath.Clean(canonical)), nil
		}
		if !errors.Is(err, windows.ERROR_FILE_NOT_FOUND) && !errors.Is(err, windows.ERROR_PATH_NOT_FOUND) {
			return "", fmt.Errorf("resolve install root %s: %w", absolute, err)
		}
		parent := filepath.Dir(ancestor)
		if parent == ancestor {
			return "", fmt.Errorf("resolve an existing ancestor of %s", absolute)
		}
		missing = append(missing, filepath.Base(ancestor))
		ancestor = parent
	}
}

func finalInstallPath(handle windows.Handle) (string, error) {
	var result error
	for _, flags := range []uint32{1, 0} {
		buffer := make([]uint16, 512)
		for {
			size, err := windows.GetFinalPathNameByHandle(handle, &buffer[0], uint32(len(buffer)), flags)
			if err != nil {
				result = err
				break
			}
			if size < uint32(len(buffer)) {
				return windows.UTF16ToString(buffer[:size]), nil
			}
			if size > 32768 {
				return "", errors.New("canonical install path is too long")
			}
			buffer = make([]uint16, size+1)
		}
	}
	return "", result
}

func (lock *installLock) close() {
	if lock == nil {
		return
	}
	lock.registration.close()
	if lock.handle != 0 {
		windows.CloseHandle(lock.handle)
		lock.handle = 0
	}
}

func (lock *installLock) startCleanup(command *exec.Cmd) error {
	if lock == nil || lock.handle == 0 {
		return errors.New("uninstall cleanup requires an active install lock")
	}
	process := windows.CurrentProcess()
	var inherited windows.Handle
	if err := windows.DuplicateHandle(process, lock.handle, process, &inherited, 0, true, windows.DUPLICATE_SAME_ACCESS); err != nil {
		return err
	}
	defer windows.CloseHandle(inherited)
	if command.SysProcAttr == nil {
		command.SysProcAttr = &syscall.SysProcAttr{HideWindow: true}
	}
	// Registration and driver cleanup has finished synchronously. The child
	// only removes this tree, so it retains the root lock; another root may
	// manage shared registration after the parent closes its transaction lock.
	command.SysProcAttr.AdditionalInheritedHandles = append(command.SysProcAttr.AdditionalInheritedHandles, syscall.Handle(inherited))
	return command.Start()
}
