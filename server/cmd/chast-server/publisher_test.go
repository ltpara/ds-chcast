package main

import (
	"os"
	"path/filepath"
	"strings"
	"testing"

	"github.com/ltpara/ds-chcast/server/internal/identity"
	"github.com/ltpara/ds-chcast/server/internal/software"
)

func hostedPublisherRelease(t *testing.T, dir, name string, body []byte, signer *identity.Server,
	version, downloadURL string) (string, string, int64) {
	t.Helper()
	if err := os.WriteFile(filepath.Join(dir, name), body, 0o644); err != nil {
		t.Fatal(err)
	}
	artifact, err := software.Load(dir, name)
	if err != nil {
		t.Fatal(err)
	}
	keyID, err := identity.PublisherKeyID(signer.PublicKeyText())
	if err != nil {
		t.Fatal(err)
	}
	signature, err := signer.SignSoftwarePublisher(keyID, version, downloadURL,
		artifact.SHA256, artifact.Size)
	if err != nil {
		t.Fatal(err)
	}
	if err := software.SavePublisherSignature(software.PublisherPath(dir, name),
		software.PublisherSignature{KeyID: keyID, Signature: signature}); err != nil {
		t.Fatal(err)
	}
	return artifact.SHA256, keyID, artifact.Size
}

func TestVerifySoftwarePublisherSelectsRotationKey(t *testing.T) {
	oldKey, err := identity.GenerateServer()
	if err != nil {
		t.Fatal(err)
	}
	newKey, err := identity.GenerateServer()
	if err != nil {
		t.Fatal(err)
	}
	outsider, err := identity.GenerateServer()
	if err != nil {
		t.Fatal(err)
	}
	keys, err := identity.ParsePublisherKeys([]string{oldKey.PublicKeyText(), newKey.PublicKeyText()})
	if err != nil {
		t.Fatal(err)
	}
	const (
		name    = "chast-2.3.0.exe"
		version = "2.3.0"
		url     = "https://downloads.example.com/software/chast-2.3.0.exe"
	)
	dir := t.TempDir()
	digest, wantID, size := hostedPublisherRelease(t, dir, name, []byte("release body"),
		newKey, version, url)
	gotID, gotSig, err := verifySoftwarePublisher(keys, dir, name, version, url, digest, size)
	if err != nil {
		t.Fatalf("verifySoftwarePublisher: %v", err)
	}
	if gotID != wantID || gotSig == "" {
		t.Fatalf("verified key id = %q, signature = %q, want %q", gotID, gotSig, wantID)
	}

	unknownDir := t.TempDir()
	digest, _, size = hostedPublisherRelease(t, unknownDir, name, []byte("release body"),
		outsider, version, url)
	if _, _, err := verifySoftwarePublisher(keys, unknownDir, name, version, url, digest, size); err == nil ||
		!strings.Contains(err.Error(), "any pinned key") {
		t.Fatalf("verifySoftwarePublisher with an unknown signer = %v", err)
	}
}
