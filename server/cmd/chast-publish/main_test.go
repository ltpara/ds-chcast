package main

import (
	"crypto/sha256"
	"encoding/hex"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"github.com/ltpara/ds-chcast/server/internal/identity"
	"github.com/ltpara/ds-chcast/server/internal/release"
	"github.com/ltpara/ds-chcast/server/internal/software"
	"github.com/ltpara/ds-chcast/server/internal/updater"
)

func TestPublishWritesVerifiableSidecar(t *testing.T) {
	dir := t.TempDir()
	keyPath := filepath.Join(dir, "publisher.key")
	release := filepath.Join(dir, "chast-2.2.0.exe")
	body := []byte("installer bytes for the publisher signature")
	if err := os.WriteFile(release, body, 0o644); err != nil {
		t.Fatal(err)
	}
	downloadURL := "https://downloads.example.com/software/chast-2.2.0.exe"
	if err := run([]string{
		"-key", keyPath,
		"-file", release,
		"-version", "2.2.0",
		"-url", downloadURL,
		"-create",
	}); err != nil {
		t.Fatalf("run: %v", err)
	}

	sidecar, err := software.LoadPublisherSignature(dir, "chast-2.2.0.exe")
	if err != nil {
		t.Fatalf("load sidecar: %v", err)
	}
	publisher, err := identity.LoadOrCreateServer(keyPath)
	if err != nil {
		t.Fatalf("load publisher key: %v", err)
	}
	sum := sha256.Sum256(body)
	notice := updater.Notice{
		Version:            "2.2.0",
		URL:                downloadURL,
		SHA256:             hex.EncodeToString(sum[:]),
		Size:               int64(len(body)),
		PublisherKeyID:     sidecar.KeyID,
		PublisherSignature: sidecar.Signature,
	}
	if err := updater.VerifyPublisher(notice, publisher.PublicKeyText()); err != nil {
		t.Fatalf("VerifyPublisher: %v", err)
	}
	notice.Size++
	if err := updater.VerifyPublisher(notice, publisher.PublicKeyText()); err == nil {
		t.Fatal("a sidecar verified a changed release size")
	}
}

func TestPublishRefusesMissingKeyAndNameMismatch(t *testing.T) {
	dir := t.TempDir()
	release := filepath.Join(dir, "chast-2.2.0.exe")
	if err := os.WriteFile(release, []byte("installer"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := run([]string{
		"-key", filepath.Join(dir, "publisher.key"),
		"-file", release,
		"-version", "2.2.0",
		"-url", "https://downloads.example.com/software/chast-2.2.0.exe",
	}); err == nil {
		t.Fatal("run accepted a missing key without --create")
	}
	if _, err := os.Stat(filepath.Join(dir, "chast-2.2.0.exe.pubsig")); !os.IsNotExist(err) {
		t.Fatal("a failed run left a sidecar behind")
	}
	if err := run([]string{
		"-key", filepath.Join(dir, "publisher.key"),
		"-file", release,
		"-version", "2.2.0",
		"-url", "https://downloads.example.com/software/other.exe",
		"-create",
	}); err == nil {
		t.Fatal("run accepted a URL whose file name differs from the release")
	}
}

func TestVerifySidecarMatchesHostedRelease(t *testing.T) {
	dir := t.TempDir()
	keyPath := filepath.Join(dir, "publisher.key")
	release := filepath.Join(dir, "chast-2.3.0-setup.exe")
	body := []byte("hosted installer bytes")
	if err := os.WriteFile(release, body, 0o644); err != nil {
		t.Fatal(err)
	}
	downloadURL := "https://downloads.example.com/software/chast-2.3.0-setup.exe"
	if err := run([]string{
		"-key", keyPath,
		"-file", release,
		"-version", "2.3.0",
		"-url", downloadURL,
		"-create",
	}); err != nil {
		t.Fatalf("publish: %v", err)
	}
	publisher, err := identity.LoadOrCreateServer(keyPath)
	if err != nil {
		t.Fatal(err)
	}
	publicKey := publisher.PublicKeyText()
	verify := func(url string) error {
		return run([]string{
			"verify-sidecar",
			"-file", release,
			"-version", "2.3.0",
			"-url", url,
			"-publisher-key", publicKey,
		})
	}
	if err := verify(downloadURL); err != nil {
		t.Fatalf("verify-sidecar: %v", err)
	}
	if err := verify(downloadURL + "-other"); err == nil {
		t.Fatal("verify-sidecar accepted a sidecar signed for another URL")
	}

	other, err := identity.GenerateServer()
	if err != nil {
		t.Fatal(err)
	}
	if err := run([]string{
		"verify-sidecar",
		"-file", release,
		"-version", "2.3.0",
		"-url", downloadURL,
		"-publisher-key", other.PublicKeyText(),
	}); err == nil {
		t.Fatal("verify-sidecar accepted a sidecar signed by an unpinned key")
	}
}

func TestManifestCommandWritesVerifiableRelease(t *testing.T) {
	dir := t.TempDir()
	keyPath := filepath.Join(dir, "publisher.key")
	releasePath := filepath.Join(dir, "chast-host.exe")
	body := []byte("host bytes for the signable release manifest")
	if err := os.WriteFile(releasePath, body, 0o644); err != nil {
		t.Fatal(err)
	}
	if err := run([]string{
		"manifest",
		"-key", keyPath,
		"-file", releasePath,
		"-version", "2.2.0",
		"-build-id", "ci-2026-12-03",
		"-create",
	}); err != nil {
		t.Fatalf("manifest: %v", err)
	}
	manifestPath := filepath.Join(dir, release.ManifestName)
	encoded, err := os.ReadFile(manifestPath)
	if err != nil {
		t.Fatal(err)
	}
	manifest, err := release.Parse(encoded)
	if err != nil {
		t.Fatal(err)
	}
	sum := sha256.Sum256(body)
	if manifest.Name != "chast-host.exe" ||
		manifest.SHA256 != hex.EncodeToString(sum[:]) ||
		manifest.Size != int64(len(body)) ||
		manifest.Version != "2.2.0" ||
		manifest.BuildID != "ci-2026-12-03" {
		t.Fatalf("manifest = %+v", manifest)
	}
	signature, err := os.ReadFile(manifestPath + ".sig")
	if err != nil {
		t.Fatal(err)
	}
	publisher, err := identity.LoadOrCreateServer(keyPath)
	if err != nil {
		t.Fatal(err)
	}
	if err := release.Verify(publisher.PublicKeyText(), encoded,
		strings.TrimSpace(string(signature))); err != nil {
		t.Fatalf("verify manifest: %v", err)
	}
}

func TestVerifyCommandAcceptsInstallerManifest(t *testing.T) {
	dir := t.TempDir()
	keyPath := filepath.Join(dir, "publisher.key")
	installer := filepath.Join(dir, "chast-0.1.0-setup.exe")
	body := []byte("single-file installer with an embedded payload")
	if err := os.WriteFile(installer, body, 0o644); err != nil {
		t.Fatal(err)
	}
	manifestPath := installer + release.InstallerManifestSuffix
	if err := run([]string{
		"manifest",
		"-key", keyPath,
		"-file", installer,
		"-version", "0.1.0",
		"-name", "chast-0.1.0-setup.exe",
		"-out", manifestPath,
		"-sig-out", manifestPath + ".sig",
		"-create",
	}); err != nil {
		t.Fatalf("manifest: %v", err)
	}
	publisher, err := identity.LoadOrCreateServer(keyPath)
	if err != nil {
		t.Fatal(err)
	}
	if err := run([]string{
		"verify",
		"-file", installer,
		"-publisher-key", publisher.PublicKeyText(),
	}); err != nil {
		t.Fatalf("verify: %v", err)
	}
	other, err := identity.GenerateServer()
	if err != nil {
		t.Fatal(err)
	}
	if err := run([]string{
		"verify",
		"-file", installer,
		"-publisher-key", other.PublicKeyText(),
	}); err == nil || !strings.Contains(err.Error(), "any pinned key") {
		t.Fatalf("verify with an unrelated key = %v", err)
	}
	if err := os.WriteFile(installer, append(body, '!'), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := run([]string{
		"verify",
		"-file", installer,
		"-publisher-key", publisher.PublicKeyText(),
	}); err == nil || !strings.Contains(err.Error(), "size") {
		t.Fatalf("verify after changing the installer = %v", err)
	}
}

func TestRecordCommandsProduceAVerifiableBundle(t *testing.T) {
	dir := t.TempDir()
	keyPath := filepath.Join(dir, "publisher.key")
	installer := filepath.Join(dir, "chast-0.2.0-setup.exe")
	body := []byte("installer bytes for the release record")
	if err := os.WriteFile(installer, body, 0o644); err != nil {
		t.Fatal(err)
	}
	if err := run([]string{
		"manifest",
		"-key", keyPath,
		"-file", installer,
		"-version", "0.2.0",
		"-create",
	}); err != nil {
		t.Fatalf("manifest: %v", err)
	}
	recordPath := filepath.Join(dir, "chast-0.2.0-release.json")
	if err := run([]string{
		"record",
		"-key", keyPath,
		"-version", "0.2.0",
		"-artifact", installer,
		"-out", recordPath,
	}); err != nil {
		t.Fatalf("record: %v", err)
	}
	publisher, err := identity.LoadOrCreateServer(keyPath)
	if err != nil {
		t.Fatal(err)
	}
	if err := run([]string{
		"verify-record",
		"-record", recordPath,
		"-publisher-key", publisher.PublicKeyText(),
	}); err != nil {
		t.Fatalf("verify-record: %v", err)
	}
	other, err := identity.GenerateServer()
	if err != nil {
		t.Fatal(err)
	}
	if err := run([]string{
		"verify-record",
		"-record", recordPath,
		"-publisher-key", other.PublicKeyText(),
	}); err == nil || !strings.Contains(err.Error(), "pinned key") {
		t.Fatalf("verify-record with an unrelated key = %v", err)
	}
	if err := os.WriteFile(installer, append(body, '!'), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := run([]string{
		"verify-record",
		"-record", recordPath,
		"-publisher-key", publisher.PublicKeyText(),
	}); err == nil {
		t.Fatal("verify-record accepted a changed artifact")
	}
}

func TestRecordDoesNotCreateAMissingKey(t *testing.T) {
	dir := t.TempDir()
	keyPath := filepath.Join(dir, "missing.key")
	installer := filepath.Join(dir, "chast-0.3.0-setup.exe")
	if err := os.WriteFile(installer, []byte("installer"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := run([]string{
		"record",
		"-key", keyPath,
		"-version", "0.3.0",
		"-artifact", installer,
	}); err == nil {
		t.Fatal("record accepted a missing key")
	}
	if _, err := os.Stat(keyPath); !os.IsNotExist(err) {
		t.Fatal("record created a publisher key as a side effect")
	}
}
