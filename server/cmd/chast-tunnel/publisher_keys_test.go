package main

import (
	"crypto/sha256"
	"encoding/hex"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"testing"

	"github.com/ltpara/ds-chcast/server/internal/identity"
)

func TestEffectivePublisherKeysPrefersTheCompiledSet(t *testing.T) {
	previous := publisherKeySet
	t.Cleanup(func() { publisherKeySet = previous })

	runtimeKey, err := identity.GenerateServer()
	if err != nil {
		t.Fatal(err)
	}
	compiledKey, err := identity.GenerateServer()
	if err != nil {
		t.Fatal(err)
	}
	publisherKeySet = compiledKey.PublicKeyText()
	keys := effectivePublisherKeys([]string{runtimeKey.PublicKeyText()})
	if len(keys) != 1 || keys[0] != compiledKey.PublicKeyText() {
		t.Fatalf("effective keys = %v, want the compiled key", keys)
	}

	publisherKeySet = ""
	keys = effectivePublisherKeys([]string{runtimeKey.PublicKeyText()})
	if len(keys) != 1 || keys[0] != runtimeKey.PublicKeyText() {
		t.Fatalf("development keys = %v, want the runtime key", keys)
	}
}

func TestApplyUpdateNeedsPublisherSignatureWithCompiledKeys(t *testing.T) {
	previous := publisherKeySet
	t.Cleanup(func() { publisherKeySet = previous })

	publisher, err := identity.GenerateServer()
	if err != nil {
		t.Fatal(err)
	}
	publisherKeySet = publisher.PublicKeyText()
	server, err := identity.GenerateServer()
	if err != nil {
		t.Fatal(err)
	}
	body := []byte("viewer image")
	sum := sha256.Sum256(body)
	digest := hex.EncodeToString(sum[:])
	downloadURL := "https://updates.example.invalid/chast-viewer.exe"
	signature, err := server.SignSoftware("1.2.3", downloadURL, digest, int64(len(body)))
	if err != nil {
		t.Fatal(err)
	}
	target := filepath.Join(t.TempDir(), "chast_viewer.exe")
	if err := os.WriteFile(target, []byte("old viewer"), 0o755); err != nil {
		t.Fatal(err)
	}

	err = runApplyUpdate([]string{
		"--version", "1.2.3",
		"--url", downloadURL,
		"--sha256", digest,
		"--size", strconv.Itoa(len(body)),
		"--signature", signature,
		"--server-pubkey", server.PublicKeyText(),
		"--target", target,
	})
	if err == nil || !strings.Contains(err.Error(), "needs --publisher-sig") {
		t.Fatalf("apply-update without a publisher signature = %v", err)
	}
}
