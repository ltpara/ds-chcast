//go:build windows

package agent

import (
	"os"
	"path/filepath"
	"testing"
	"time"

	"golang.org/x/sys/windows"
)

// openLikeIfstream holds path the way MSVC std::ifstream does: read/write
// sharing but no delete sharing, which blocks a replacing rename.
func openLikeIfstream(t *testing.T, path string) windows.Handle {
	t.Helper()
	name, err := windows.UTF16PtrFromString(path)
	if err != nil {
		t.Fatal(err)
	}
	handle, err := windows.CreateFile(name, windows.GENERIC_READ,
		windows.FILE_SHARE_READ|windows.FILE_SHARE_WRITE, nil, windows.OPEN_EXISTING, windows.FILE_ATTRIBUTE_NORMAL, 0)
	if err != nil {
		t.Fatal(err)
	}
	return handle
}

func TestPolicyStateReplaceRetriesReaderSharingViolation(t *testing.T) {
	path := filepath.Join(t.TempDir(), "policy.json")
	if err := savePolicyState(path, &DevicePolicy{Mode: "open", PolicyVersion: 1}, time.Now()); err != nil {
		t.Fatal(err)
	}

	saved := policyRenameDelays
	policyRenameDelays = nil
	handle := openLikeIfstream(t, path)
	err := savePolicyState(path, &DevicePolicy{Mode: "open", PolicyVersion: 2}, time.Now())
	windows.CloseHandle(handle)
	policyRenameDelays = saved
	if err == nil {
		t.Skip("this file system replaced a file held without delete sharing")
	}
	if !transientReplaceError(err) {
		t.Fatalf("a reader's sharing violation is not classified as transient: %v", err)
	}

	handle = openLikeIfstream(t, path)
	released := make(chan struct{})
	go func() {
		time.Sleep(40 * time.Millisecond)
		windows.CloseHandle(handle)
		close(released)
	}()
	err = savePolicyState(path, &DevicePolicy{Mode: "open", PolicyVersion: 3}, time.Now())
	<-released
	if err != nil {
		t.Fatalf("a briefly held marker was not replaced after a retry: %v", err)
	}
	stored, _, err := loadPolicyState(path)
	if err != nil || stored == nil || stored.PolicyVersion != 3 {
		t.Fatalf("retried replacement lost the new policy: %+v %v", stored, err)
	}
	if leftovers, _ := filepath.Glob(filepath.Join(filepath.Dir(path), ".policy-*.tmp")); len(leftovers) != 0 {
		t.Fatalf("temporary policy files left behind: %v", leftovers)
	}
	_ = os.Remove(path)
}

// A reader that shares delete access, as chast-host does, must not delay the
// replacement at all and keeps reading the file it opened.
func TestPolicyStateReplaceSucceedsUnderSharedReader(t *testing.T) {
	path := filepath.Join(t.TempDir(), "policy.json")
	if err := savePolicyState(path, &DevicePolicy{Mode: "open", PolicyVersion: 1}, time.Now()); err != nil {
		t.Fatal(err)
	}
	name, err := windows.UTF16PtrFromString(path)
	if err != nil {
		t.Fatal(err)
	}
	handle, err := windows.CreateFile(name, windows.GENERIC_READ,
		windows.FILE_SHARE_READ|windows.FILE_SHARE_WRITE|windows.FILE_SHARE_DELETE,
		nil, windows.OPEN_EXISTING, windows.FILE_ATTRIBUTE_NORMAL, 0)
	if err != nil {
		t.Fatal(err)
	}
	defer windows.CloseHandle(handle)

	saved := policyRenameDelays
	policyRenameDelays = nil
	defer func() { policyRenameDelays = saved }()
	for version := uint32(2); version <= 20; version++ {
		if err := savePolicyState(path, &DevicePolicy{Mode: "open", PolicyVersion: version}, time.Now()); err != nil {
			t.Fatalf("replacement %d failed under a delete-sharing reader: %v", version, err)
		}
	}
	stored, _, err := loadPolicyState(path)
	if err != nil || stored == nil || stored.PolicyVersion != 20 {
		t.Fatalf("replacement lost the newest policy: %+v %v", stored, err)
	}
	old := make([]byte, 64)
	var read uint32
	if err := windows.ReadFile(handle, old, &read, nil); err != nil || read == 0 {
		t.Fatalf("the reader lost its original file: read=%d err=%v", read, err)
	}
}
