package main

import (
	"os"
	"path/filepath"
	"strings"
	"testing"

	"github.com/ltpara/ds-chcast/server/internal/identity"
	"github.com/ltpara/ds-chcast/server/internal/release"
)

func writeSignedInstaller(t *testing.T, dir string, body []byte) (string, string) {
	t.Helper()
	publisher, err := identity.GenerateServer()
	if err != nil {
		t.Fatal(err)
	}
	installer := filepath.Join(dir, "chast-0.1.0-setup.exe")
	if err := os.WriteFile(installer, body, 0o644); err != nil {
		t.Fatal(err)
	}
	keyID, err := identity.PublisherKeyID(publisher.PublicKeyText())
	if err != nil {
		t.Fatal(err)
	}
	encoded, err := release.Encode(release.Manifest{
		KeyID:   keyID,
		Name:    filepath.Base(installer),
		Version: "0.1.0",
		Size:    int64(len(body)),
		SHA256:  release.Digest(body),
		BuildID: "ci",
	})
	if err != nil {
		t.Fatal(err)
	}
	signature, err := publisher.SignReleaseManifest(encoded)
	if err != nil {
		t.Fatal(err)
	}
	manifestPath := installer + release.InstallerManifestSuffix
	signaturePath := manifestPath + ".sig"
	if err := os.WriteFile(manifestPath, encoded, 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(signaturePath, []byte(signature+"\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	return installer, publisher.PublicKeyText()
}

func TestVerifyInstallerAtChecksTheWholeFile(t *testing.T) {
	dir := t.TempDir()
	body := []byte("installer with an embedded payload")
	installer, publicKey := writeSignedInstaller(t, dir, body)
	if err := verifyInstallerAt(installer, "", "", []string{publicKey}); err != nil {
		t.Fatalf("verifyInstallerAt: %v", err)
	}
	if err := verifyInstallerAt(installer, "", "", nil); err == nil ||
		!strings.Contains(err.Error(), "--publisher-key") {
		t.Fatalf("verify without a pinned key = %v", err)
	}
	if err := os.WriteFile(installer, append(body, '!'), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := verifyInstallerAt(installer, "", "", []string{publicKey}); err == nil {
		t.Fatal("a changed installer verified")
	}
}

func TestInstallerVerificationStaysBoundToTheOpenedFile(t *testing.T) {
	dir := t.TempDir()
	body := []byte("installer verified through an open handle")
	installer, publicKey := writeSignedInstaller(t, dir, body)
	keys, err := identity.ParsePublisherKeys([]string{publicKey})
	if err != nil {
		t.Fatal(err)
	}
	handle, err := os.Open(installer)
	if err != nil {
		t.Fatal(err)
	}
	defer handle.Close()

	// A same-named installer with different bytes stands in for a replacement
	// at the verified path. Verification must use the opened handle, not
	// reopen that path.
	replacementDir := t.TempDir()
	replacementBody := make([]byte, len(body))
	for i := range replacementBody {
		replacementBody[i] = 'x'
	}
	replacement, _ := writeSignedInstaller(t, replacementDir, replacementBody)
	if _, err := verifyInstallerForInstall(handle, replacement, keys, false); err == nil {
		t.Fatal("verification switched to the replacement path")
	}

	verified, err := verifyInstallerForInstall(handle, installer, keys, false)
	if err != nil {
		t.Fatalf("verifyInstallerForInstall: %v", err)
	}
	if verified.SHA256 != release.Digest(body) {
		t.Fatalf("verified digest %s, want the opened file's digest", verified.SHA256)
	}
}

func TestVerifyInstallerForInstallRequiresPinnedRelease(t *testing.T) {
	dir := t.TempDir()
	body := []byte("installer with an embedded payload")
	installer, publicKey := writeSignedInstaller(t, dir, body)
	keys, err := identity.ParsePublisherKeys([]string{publicKey})
	if err != nil {
		t.Fatal(err)
	}
	file, err := os.Open(installer)
	if err != nil {
		t.Fatal(err)
	}
	defer file.Close()
	verified, err := verifyInstallerForInstall(file, installer, keys, false)
	if err != nil {
		t.Fatalf("verifyInstallerForInstall: %v", err)
	}
	if verified.Name != filepath.Base(installer) {
		t.Fatalf("verified %q, want %q", verified.Name, filepath.Base(installer))
	}

	if _, err := verifyInstallerForInstall(file, installer, nil, false); err == nil ||
		!strings.Contains(err.Error(), "no pinned release publisher key") {
		t.Fatalf("unsigned release = %v", err)
	}
	if _, err := verifyInstallerForInstall(file, installer, keys, true); err == nil ||
		!strings.Contains(err.Error(), "cannot skip") {
		t.Fatalf("signed release with unsigned override = %v", err)
	}
	other, err := identity.GenerateServer()
	if err != nil {
		t.Fatal(err)
	}
	otherKeys, err := identity.ParsePublisherKeys([]string{other.PublicKeyText()})
	if err != nil {
		t.Fatal(err)
	}
	if _, err := verifyInstallerForInstall(file, installer, otherKeys, false); err == nil ||
		!strings.Contains(err.Error(), "does not match any pinned key") {
		t.Fatalf("wrong pinned key = %v", err)
	}

	manifestPath := installer + release.InstallerManifestSuffix
	if err := os.Remove(manifestPath + ".sig"); err != nil {
		t.Fatal(err)
	}
	if _, err := verifyInstallerForInstall(file, installer, keys, false); err == nil ||
		!strings.Contains(err.Error(), "read signature") {
		t.Fatalf("missing signature = %v", err)
	}
	if err := os.Remove(manifestPath); err != nil {
		t.Fatal(err)
	}
	if _, err := verifyInstallerForInstall(file, installer, keys, false); err == nil ||
		!strings.Contains(err.Error(), "read manifest") {
		t.Fatalf("missing manifest = %v", err)
	}
}

func TestDevelopmentBuildAllowsUnsignedInstallOnlyWhenMarked(t *testing.T) {
	previous := allowUnsignedInstaller
	allowUnsignedInstaller = ""
	t.Cleanup(func() { allowUnsignedInstaller = previous })

	installer := filepath.Join(t.TempDir(), "chast-setup.exe")
	if err := os.WriteFile(installer, []byte("development stub"), 0o755); err != nil {
		t.Fatal(err)
	}
	file, err := os.Open(installer)
	if err != nil {
		t.Fatal(err)
	}
	defer file.Close()
	if _, err := verifyInstallerForInstall(file, installer, nil, true); err == nil ||
		!strings.Contains(err.Error(), "no pinned") {
		t.Fatalf("unmarked development build = %v", err)
	}

	allowUnsignedInstaller = "1"
	if _, err := verifyInstallerForInstall(file, installer, nil, true); err != nil {
		t.Fatalf("marked development build: %v", err)
	}
}

func TestBuildPublisherKeysUsesThePinnedRotationSet(t *testing.T) {
	previous := publisherKeySet
	t.Cleanup(func() { publisherKeySet = previous })
	first, err := identity.GenerateServer()
	if err != nil {
		t.Fatal(err)
	}
	second, err := identity.GenerateServer()
	if err != nil {
		t.Fatal(err)
	}
	publisherKeySet = first.PublicKeyText() + "," + second.PublicKeyText()
	keys, err := buildPublisherKeys()
	if err != nil || len(keys) != 2 {
		t.Fatalf("buildPublisherKeys = %d keys, %v", len(keys), err)
	}
	publisherKeySet = first.PublicKeyText() + "," + first.PublicKeyText()
	if _, err := buildPublisherKeys(); err == nil ||
		!strings.Contains(err.Error(), "duplicate") {
		t.Fatalf("duplicate compiled keys = %v", err)
	}
}
