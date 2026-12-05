package setup

import (
	"errors"
	"fmt"
	"os"
	"strings"
	"syscall"
	"unsafe"

	"golang.org/x/sys/windows/registry"
)

type installRegistrationBackup struct {
	keys     []*registryBackup
	shortcut *installBackup
}

type registryBackup struct {
	root     registry.Key
	path     string
	exists   bool
	values   map[string]registryBackupValue
	children map[string]*registryBackup
}

type registryBackupValue struct {
	kind uint32
	data []byte
}

func snapshotInstallRegistration(opts Options) (*installRegistrationBackup, error) {
	backup := &installRegistrationBackup{}
	var paths []string
	if opts.Register {
		path, err := uninstallKey(opts)
		if err != nil {
			return nil, err
		}
		paths = append(paths, path)
	}
	if opts.Protocol {
		path, err := protocolKey(opts)
		if err != nil {
			return nil, err
		}
		paths = append(paths, path)
	}
	for _, path := range paths {
		root := registry.CURRENT_USER
		if strings.HasPrefix(path, `HKLM\`) {
			root = registry.LOCAL_MACHINE
		}
		key, err := snapshotRegistry(root, path[5:], 0)
		if err != nil {
			return nil, fmt.Errorf("snapshot registration %s: %w", path, err)
		}
		backup.keys = append(backup.keys, key)
	}
	if opts.Shortcut {
		path, err := shortcutPath(opts)
		if err != nil {
			return nil, err
		}
		backup.shortcut, err = snapshotFiles([]string{path})
		if err != nil {
			return nil, err
		}
	}
	return backup, nil
}

func snapshotRegistry(root registry.Key, path string, depth int) (*registryBackup, error) {
	if depth > 64 {
		return nil, errors.New("registration nesting is too deep")
	}
	backup := &registryBackup{root: root, path: path, values: map[string]registryBackupValue{}, children: map[string]*registryBackup{}}
	key, err := registry.OpenKey(root, path, registry.READ)
	if errors.Is(err, registry.ErrNotExist) {
		return backup, nil
	}
	if err != nil {
		return nil, err
	}
	defer key.Close()
	backup.exists = true
	names, err := key.ReadValueNames(-1)
	if err != nil {
		return nil, err
	}
	for _, name := range names {
		size, kind, err := key.GetValue(name, nil)
		if err != nil && !errors.Is(err, registry.ErrShortBuffer) {
			return nil, err
		}
		if size > 16<<20 {
			return nil, errors.New("registration value is too large")
		}
		data := make([]byte, size)
		actual, kind, err := key.GetValue(name, data)
		if err != nil {
			return nil, err
		}
		backup.values[name] = registryBackupValue{kind: kind, data: data[:actual]}
	}
	children, err := key.ReadSubKeyNames(-1)
	if err != nil {
		return nil, err
	}
	for _, name := range children {
		child, err := snapshotRegistry(root, path+`\`+name, depth+1)
		if err != nil {
			return nil, err
		}
		backup.children[name] = child
	}
	return backup, nil
}

func (backup *installRegistrationBackup) restore() error {
	var result error
	for _, key := range backup.keys {
		result = errors.Join(result, key.restore())
	}
	return errors.Join(result, backup.shortcut.restore())
}

func (backup *installRegistrationBackup) discard() {
	backup.shortcut.discard()
}

// relocate moves the shortcut backup, taken in %TEMP% during the
// transaction, below root so a recovery record there can rely on it.
func (backup *installRegistrationBackup) relocate(root string) error {
	if backup == nil {
		return nil
	}
	return backup.shortcut.relocate(root)
}

func (backup *installRegistrationBackup) recoveryRecord() any {
	keys := make([]any, 0, len(backup.keys))
	for _, key := range backup.keys {
		keys = append(keys, key.recoveryRecord())
	}
	return map[string]any{"keys": keys, "shortcut": backup.shortcut.recoveryRecord()}
}

func (backup *registryBackup) recoveryRecord() any {
	hive := "HKCU"
	if backup.root == registry.LOCAL_MACHINE {
		hive = "HKLM"
	}
	values := map[string]any{}
	for name, value := range backup.values {
		values[name] = map[string]any{"type": value.kind, "data": value.data}
	}
	children := map[string]any{}
	for name, child := range backup.children {
		children[name] = child.recoveryRecord()
	}
	return map[string]any{"hive": hive, "path": backup.path, "exists": backup.exists, "values": values, "children": children}
}

func (backup *registryBackup) restore() error {
	if !backup.exists {
		return deleteRegistryTree(backup.root, backup.path)
	}
	key, _, err := registry.CreateKey(backup.root, backup.path, registry.ALL_ACCESS)
	if err != nil {
		return err
	}
	defer key.Close()
	names, err := key.ReadValueNames(-1)
	if err != nil {
		return err
	}
	for _, name := range names {
		if _, exists := backup.values[name]; !exists {
			if err := key.DeleteValue(name); err != nil {
				return err
			}
		}
	}
	for name, value := range backup.values {
		encoded, err := syscall.UTF16PtrFromString(name)
		if err != nil {
			return err
		}
		var data unsafe.Pointer
		if len(value.data) > 0 {
			data = unsafe.Pointer(&value.data[0])
		}
		status, _, _ := advapi32.NewProc("RegSetValueExW").Call(uintptr(key), uintptr(unsafe.Pointer(encoded)), 0,
			uintptr(value.kind), uintptr(data), uintptr(len(value.data)))
		if status != 0 {
			return syscall.Errno(status)
		}
	}
	children, err := key.ReadSubKeyNames(-1)
	if err != nil {
		return err
	}
	for _, name := range children {
		if _, exists := backup.children[name]; !exists {
			if err := deleteRegistryTree(backup.root, backup.path+`\`+name); err != nil {
				return err
			}
		}
	}
	for _, child := range backup.children {
		if err := child.restore(); err != nil {
			return err
		}
	}
	return nil
}

func deleteRegistryTree(root registry.Key, path string) error {
	key, err := registry.OpenKey(root, path, registry.READ)
	if errors.Is(err, registry.ErrNotExist) {
		return nil
	}
	if err != nil {
		return err
	}
	children, err := key.ReadSubKeyNames(-1)
	key.Close()
	if err != nil {
		return err
	}
	for _, name := range children {
		if err := deleteRegistryTree(root, path+`\`+name); err != nil {
			return err
		}
	}
	err = registry.DeleteKey(root, path)
	if errors.Is(err, os.ErrNotExist) {
		return nil
	}
	return err
}
