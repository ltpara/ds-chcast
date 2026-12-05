//go:build !windows

package setup

import "testing"

// Non-Windows preflight does not inspect machine state.
func stubInstallPreflight(t *testing.T) { t.Helper() }
