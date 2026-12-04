package setup

import (
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"os/exec"
	"path/filepath"
	"strings"
	"syscall"
	"unsafe"

	"golang.org/x/sys/windows"
)

type installLock struct {
	handle windows.Handle
}

func acquireInstallLock(root string) (*installLock, error) {
	canonical, err := canonicalInstallRoot(root)
	if err != nil {
		return nil, err
	}
	digest := sha256.Sum256([]byte(canonical))
	name, err := windows.UTF16PtrFromString(`Global\chast-install-` + hex.EncodeToString(digest[:]))
	if err != nil {
		return nil, err
	}
	user, err := windows.GetCurrentProcessToken().GetTokenUser()
	if err != nil {
		return nil, err
	}
	descriptor, err := windows.SecurityDescriptorFromString(
		"D:P(A;;0x00100000;;;SY)(A;;0x00100000;;;BA)(A;;0x00100000;;;" + user.User.Sid.String() + ")")
	if err != nil {
		return nil, err
	}
	attributes := windows.SecurityAttributes{SecurityDescriptor: descriptor}
	attributes.Length = uint32(unsafe.Sizeof(attributes))
	handle, err := windows.CreateMutexEx(&attributes, name, 0, windows.SYNCHRONIZE)
	if err != nil {
		if handle != 0 {
			windows.CloseHandle(handle)
		}
		if errors.Is(err, windows.ERROR_ALREADY_EXISTS) {
			return nil, fmt.Errorf("%w for %s", ErrInstallBusy, root)
		}
		return nil, fmt.Errorf("create install lock for %s: %w", root, err)
	}
	return &installLock{handle: handle}, nil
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
	if lock != nil && lock.handle != 0 {
		windows.CloseHandle(lock.handle)
		lock.handle = 0
	}
}

func (lock *installLock) startCleanup(command *exec.Cmd) error {
	if lock == nil || lock.handle == 0 {
		return errors.New("uninstall cleanup requires an active install lock")
	}
	var inherited windows.Handle
	process := windows.CurrentProcess()
	if err := windows.DuplicateHandle(process, lock.handle, process, &inherited, 0, true, windows.DUPLICATE_SAME_ACCESS); err != nil {
		return err
	}
	defer windows.CloseHandle(inherited)
	if command.SysProcAttr == nil {
		command.SysProcAttr = &syscall.SysProcAttr{HideWindow: true}
	}
	command.SysProcAttr.AdditionalInheritedHandles = append(command.SysProcAttr.AdditionalInheritedHandles, syscall.Handle(inherited))
	return command.Start()
}
