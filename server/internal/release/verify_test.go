package release

import (
	"os"
	"path/filepath"
	"strings"
	"testing"

	"github.com/ltpara/ds-chcast/server/internal/identity"
)

func signedInstallerManifest(t *testing.T, dir string, body []byte,
	publisher *identity.Server) (path string, encoded []byte, signature string) {
	t.Helper()
	path = filepath.Join(dir, "chast-0.1.0-setup.exe")
	if err := os.WriteFile(path, body, 0o644); err != nil {
		t.Fatal(err)
	}
	keyID, err := identity.PublisherKeyID(publisher.PublicKeyText())
	if err != nil {
		t.Fatal(err)
	}
	encoded, err = Encode(Manifest{
		KeyID:   keyID,
		Name:    filepath.Base(path),
		Version: "0.1.0",
		Size:    int64(len(body)),
		SHA256:  Digest(body),
		BuildID: "ci-installer",
	})
	if err != nil {
		t.Fatal(err)
	}
	signature, err = publisher.SignReleaseManifest(encoded)
	if err != nil {
		t.Fatal(err)
	}
	return path, encoded, signature
}

func TestVerifyArtifactFileAcceptsSignedInstaller(t *testing.T) {
	publisher, err := identity.GenerateServer()
	if err != nil {
		t.Fatal(err)
	}
	older, err := identity.GenerateServer()
	if err != nil {
		t.Fatal(err)
	}
	pins, err := identity.ParsePublisherKeys([]string{
		older.PublicKeyText(), publisher.PublicKeyText()})
	if err != nil {
		t.Fatal(err)
	}
	path, encoded, signature := signedInstallerManifest(t, t.TempDir(),
		[]byte("installer bytes"), publisher)
	manifest, err := VerifyArtifactFile(path, encoded, signature, pins)
	if err != nil {
		t.Fatalf("VerifyArtifactFile: %v", err)
	}
	if manifest.Version != "0.1.0" || manifest.BuildID != "ci-installer" {
		t.Fatalf("manifest = %+v", manifest)
	}
}

func TestVerifyArtifactUsesTheOpenedHandle(t *testing.T) {
	publisher, err := identity.GenerateServer()
	if err != nil {
		t.Fatal(err)
	}
	pins, err := identity.ParsePublisherKeys([]string{publisher.PublicKeyText()})
	if err != nil {
		t.Fatal(err)
	}
	dir := t.TempDir()
	body := []byte("the verified installer bytes")
	path, encoded, signature := signedInstallerManifest(t, dir, body, publisher)
	handle, err := os.Open(path)
	if err != nil {
		t.Fatal(err)
	}
	defer handle.Close()

	// A same-named file with the same size but different bytes stands in for
	// a replacement at the verified path.
	otherDir := t.TempDir()
	other := filepath.Join(otherDir, filepath.Base(path))
	replacement := make([]byte, len(body))
	for i := range replacement {
		replacement[i] = 'x'
	}
	if err := os.WriteFile(other, replacement, 0o644); err != nil {
		t.Fatal(err)
	}
	manifest, err := VerifyArtifact(handle, other, encoded, signature, pins)
	if err != nil {
		t.Fatalf("VerifyArtifact: %v", err)
	}
	if manifest.SHA256 != Digest(body) {
		t.Fatalf("verified digest %s, want the opened handle digest", manifest.SHA256)
	}
	if _, err := VerifyArtifactFile(other, encoded, signature, pins); err == nil {
		t.Fatal("the replaced path verified against the original manifest")
	}
}

func TestVerifyArtifactFileRejectsMismatchAndUnknownSigner(t *testing.T) {
	publisher, err := identity.GenerateServer()
	if err != nil {
		t.Fatal(err)
	}
	outsider, err := identity.GenerateServer()
	if err != nil {
		t.Fatal(err)
	}
	pins, err := identity.ParsePublisherKeys([]string{publisher.PublicKeyText()})
	if err != nil {
		t.Fatal(err)
	}
	dir := t.TempDir()
	body := []byte("installer bytes")
	path, encoded, signature := signedInstallerManifest(t, dir, body, publisher)

	t.Run("changed contents", func(t *testing.T) {
		if err := os.WriteFile(path, append(body, '!'), 0o644); err != nil {
			t.Fatal(err)
		}
		if _, err := VerifyArtifactFile(path, encoded, signature, pins); err == nil ||
			!strings.Contains(err.Error(), "size") {
			t.Fatalf("changed installer = %v", err)
		}
		if err := os.WriteFile(path, body, 0o644); err != nil {
			t.Fatal(err)
		}
	})
	t.Run("renamed artifact", func(t *testing.T) {
		renamed := filepath.Join(dir, "other-setup.exe")
		if err := os.WriteFile(renamed, body, 0o644); err != nil {
			t.Fatal(err)
		}
		if _, err := VerifyArtifactFile(renamed, encoded, signature, pins); err == nil ||
			!strings.Contains(err.Error(), "names") {
			t.Fatalf("renamed installer = %v", err)
		}
	})
	t.Run("signature from another key", func(t *testing.T) {
		if _, err := VerifyArtifactFile(path, encoded, signature,
			mustParseKeys(t, outsider.PublicKeyText())); err == nil ||
			!strings.Contains(err.Error(), "any pinned key") {
			t.Fatalf("outsider pin = %v", err)
		}
	})
	t.Run("tampered manifest", func(t *testing.T) {
		tampered := append([]byte(nil), encoded...)
		tampered[len(tampered)-2] ^= 0x01
		if _, err := VerifyArtifactFile(path, tampered, signature, pins); err == nil {
			t.Fatal("tampered manifest verified")
		}
	})
	t.Run("no pins", func(t *testing.T) {
		if _, err := VerifyArtifactFile(path, encoded, signature, nil); err == nil ||
			!strings.Contains(err.Error(), "pinned publisher key") {
			t.Fatalf("empty pin set = %v", err)
		}
	})
}

func TestManifestAndSignatureReadersAreBounded(t *testing.T) {
	dir := t.TempDir()
	oversizedManifest := filepath.Join(dir, "oversized.release-manifest")
	if err := os.WriteFile(oversizedManifest, []byte(strings.Repeat("x", MaxManifestBytes+1)), 0o644); err != nil {
		t.Fatal(err)
	}
	if _, err := ReadManifest(oversizedManifest); err == nil ||
		!strings.Contains(err.Error(), "size range") {
		t.Fatalf("oversized manifest = %v", err)
	}
	oversizedSignature := filepath.Join(dir, "oversized.sig")
	if err := os.WriteFile(oversizedSignature, []byte(strings.Repeat("x", MaxSignatureBytes+1)), 0o644); err != nil {
		t.Fatal(err)
	}
	if _, err := ReadSignature(oversizedSignature); err == nil ||
		!strings.Contains(err.Error(), "size range") {
		t.Fatalf("oversized signature = %v", err)
	}
}

func mustParseKeys(t *testing.T, values ...string) []identity.PublisherKey {
	t.Helper()
	keys, err := identity.ParsePublisherKeys(values)
	if err != nil {
		t.Fatal(err)
	}
	return keys
}
