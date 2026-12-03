package release

import (
	"crypto/ed25519"
	"crypto/rand"
	"strings"
	"testing"

	"github.com/ltpara/ds-chcast/server/internal/identity"
)

func TestManifestSignAndVerify(t *testing.T) {
	publicKey, privateKey, err := ed25519.GenerateKey(rand.Reader)
	if err != nil {
		t.Fatal(err)
	}
	publicText := identity.PublicKeyText(publicKey)
	keyID, err := KeyID(publicText)
	if err != nil {
		t.Fatal(err)
	}
	encoded, err := Encode(Manifest{
		KeyID:   keyID,
		Name:    "chast-host.exe",
		Version: "2.2.0",
		Size:    1234,
		SHA256:  strings.Repeat("a", 64),
		BuildID: "build-2026-12-03",
	})
	if err != nil {
		t.Fatal(err)
	}
	parsed, err := Parse(encoded)
	if err != nil {
		t.Fatal(err)
	}
	if parsed.KeyID != keyID || parsed.Name != "chast-host.exe" || parsed.Size != 1234 {
		t.Fatalf("parsed = %+v", parsed)
	}
	signature, err := Sign(privateKey, encoded)
	if err != nil {
		t.Fatal(err)
	}
	if err := Verify(publicText, encoded, signature); err != nil {
		t.Fatal(err)
	}
	if err := Verify(publicText, append(encoded, ' '), signature); err == nil {
		t.Fatal("a changed manifest verified")
	}
}

func TestManifestRejectsNonCanonicalInput(t *testing.T) {
	valid := "chast-release-manifest-v1\n" +
		"key_id=0123456789abcdef\n" +
		"name=chast-host.exe\n" +
		"version=1.0.0\n" +
		"size=10\n" +
		"sha256=" + strings.Repeat("a", 64) + "\n" +
		"build_id=test\n"
	if _, err := Parse([]byte(valid)); err != nil {
		t.Fatal(err)
	}
	for name, body := range map[string]string{
		"missing newline": strings.TrimSuffix(valid, "\n"),
		"wrong order": strings.Replace(valid,
			"key_id=0123456789abcdef\nname=chast-host.exe",
			"name=chast-host.exe\nkey_id=0123456789abcdef", 1),
		"leading zero size": strings.Replace(valid, "size=10", "size=010", 1),
		"trailing field":    valid + "extra=1\n",
	} {
		if _, err := Parse([]byte(body)); err == nil {
			t.Fatalf("%s was accepted", name)
		}
	}
}

func TestInstallerManifestSuffixIsNotAnExternalAppManifest(t *testing.T) {
	// Windows loads "<exe>.manifest" as the application manifest. Reusing that
	// name for a signed release record makes the installer lose its arguments.
	if InstallerManifestSuffix == ".manifest" {
		t.Fatal("installer manifest suffix collides with the Windows external application manifest")
	}
	if !strings.HasSuffix(InstallerManifestSuffix, ".release-manifest") {
		t.Fatalf("unexpected installer manifest suffix %q", InstallerManifestSuffix)
	}
	if InstallerSignatureSuffix != InstallerManifestSuffix+".sig" {
		t.Fatalf("signature suffix %q does not extend %q", InstallerSignatureSuffix, InstallerManifestSuffix)
	}
}
