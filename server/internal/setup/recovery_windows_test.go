//go:build windows

package setup

import (
	"fmt"
	"os"
	"path/filepath"
	"testing"
)

func TestRecoveryCleanupRejectsBackupJunction(t *testing.T) {
	fixture := t.TempDir()
	root := mkdirWithFile(t, filepath.Join(fixture, "installed"))
	foreign := mkdirWithFile(t, filepath.Join(fixture, "other-install", installBackupPrefix+"owned"))
	alias := filepath.Join(root, installBackupPrefix+"junction")
	if output, err := runPowerShell(fmt.Sprintf("New-Item -ItemType Junction -Path '%s' -Target '%s' | Out-Null",
		psQuote(alias), psQuote(foreign))); err != nil {
		t.Fatalf("create isolated test junction: %v (%s)", err, output)
	}
	t.Cleanup(func() { os.Remove(alias) })
	record := writeTestRecoveryRecord(t, root, alias, "")
	if err := removeObsoleteInstallRecovery(root, []string{record}); err == nil {
		t.Fatal("backup junction accepted for recursive removal")
	}
	for _, kept := range []string{record, alias, filepath.Join(foreign, "000000")} {
		if _, err := os.Lstat(kept); err != nil {
			t.Fatalf("junction recovery data removed: %s %v", kept, err)
		}
	}
}
