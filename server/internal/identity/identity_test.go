package identity

import (
	"crypto/ed25519"
	"os"
	"path/filepath"
	"runtime"
	"testing"
	"time"
)

func TestHostSecretDerivesStableIdentity(t *testing.T) {
	a := PrivateKeyFromSecret("host-secret")
	b := PrivateKeyFromSecret("host-secret")
	c := PrivateKeyFromSecret("another-secret")
	if !a.Equal(b) {
		t.Fatal("the same secret derived different keys")
	}
	if a.Equal(c) {
		t.Fatal("different secrets derived the same key")
	}
	if len(a.Public().(ed25519.PublicKey)) != ed25519.PublicKeySize {
		t.Fatal("unexpected public key size")
	}
}

func TestMessageSignatureRejectsTamper(t *testing.T) {
	priv := PrivateKeyFromSecret("host-secret")
	pub := priv.Public().(ed25519.PublicKey)
	msg := RegisterMessage("devbox", "AB12", 1700000000)
	sig := Sign(priv, msg)
	if !Verify(pub, msg, sig) {
		t.Fatal("valid signature rejected")
	}
	if Verify(pub, RegisterMessage("devbox", "AB13", 1700000000), sig) {
		t.Fatal("signature accepted for a different fingerprint")
	}
	if Verify(pub, RegisterMessage("other", "AB12", 1700000000), sig) {
		t.Fatal("signature accepted for a different id")
	}
	if Verify(pub, msg, "not-base64") {
		t.Fatal("malformed signature accepted")
	}
}

func TestHostDenialSignatureBindsTimestamp(t *testing.T) {
	priv := PrivateKeyFromSecret("host-secret")
	pub := priv.Public().(ed25519.PublicKey)
	message := HostAuditDenialMessage("devbox", "203.0.113.9:5000", 9, 1700000000000, "refused", 1700000010)
	signature := Sign(priv, message)
	if !Verify(pub, message, signature) {
		t.Fatal("valid denial signature rejected")
	}
	if Verify(pub, HostAuditDenialMessage("devbox", "203.0.113.9:5000", 9, 1700000000000, "refused", 1700000020), signature) {
		t.Fatal("denial signature accepted after changing the request timestamp")
	}
}

func TestHostRecordingUploadSignatureBindsOperationAndOffset(t *testing.T) {
	priv := PrivateKeyFromSecret("host-secret")
	pub := priv.Public().(ed25519.PublicKey)
	message := HostRecordingUploadMessage("devbox", "PATCH", "upload-1", 1700000000,
		4096, 8192, "chunk-sha256")
	signature := Sign(priv, message)
	if !Verify(pub, message, signature) {
		t.Fatal("valid recording upload signature rejected")
	}
	for _, changed := range [][]byte{
		HostRecordingUploadMessage("other", "PATCH", "upload-1", 1700000000, 4096, 8192, "chunk-sha256"),
		HostRecordingUploadMessage("devbox", "POST", "upload-1", 1700000000, 4096, 8192, "chunk-sha256"),
		HostRecordingUploadMessage("devbox", "PATCH", "upload-1", 1700000000, 8192, 8192, "chunk-sha256"),
		HostRecordingUploadMessage("devbox", "PATCH", "upload-1", 1700000001, 4096, 8192, "chunk-sha256"),
		HostRecordingUploadMessage("devbox", "PATCH", "upload-1", 1700000000, 4096, 8192, "different"),
		HostAuditFileMessage("devbox", "upload-1", "incoming", "recording.mp4", 8192, 1700000000000, true, ""),
	} {
		if Verify(pub, changed, signature) {
			t.Fatal("signature accepted a changed upload request")
		}
	}
}

func TestMigrateSignatureBindsBothIDs(t *testing.T) {
	priv := PrivateKeyFromSecret("host-secret")
	pub := priv.Public().(ed25519.PublicKey)
	sig := Sign(priv, MigrateMessage("oldbox", "newbox", 1700000000))
	if !Verify(pub, MigrateMessage("oldbox", "newbox", 1700000000), sig) {
		t.Fatal("valid migration signature rejected")
	}
	if Verify(pub, MigrateMessage("otherbox", "newbox", 1700000000), sig) {
		t.Fatal("migration signature accepted for a different old id")
	}
	if Verify(pub, MigrateMessage("oldbox", "otherbox", 1700000000), sig) {
		t.Fatal("migration signature accepted for a different new id")
	}
	if Verify(pub, RegisterMessage("newbox", "", 1700000000), sig) {
		t.Fatal("migration signature doubled as a registration proof")
	}
}

func TestHostMetadataSignature(t *testing.T) {
	priv := PrivateKeyFromSecret("host-secret")
	pub := priv.Public().(ed25519.PublicKey)
	sig := Sign(priv, HostMetadataMessage("devbox", "Dev Box", "windows/amd64", "1.2.3"))
	if !Verify(pub, HostMetadataMessage("devbox", "Dev Box", "windows/amd64", "1.2.3"), sig) {
		t.Fatal("valid metadata signature rejected")
	}
	if Verify(pub, HostMetadataMessage("devbox", "Dev Box", "windows/amd64", "1.2.4"), sig) {
		t.Fatal("metadata signature accepted for a different version")
	}
	if Verify(pub, HostMetadataMessage("other", "Dev Box", "windows/amd64", "1.2.3"), sig) {
		t.Fatal("metadata signature accepted for a different id")
	}
	if Verify(pub, HostMetadataMessage("devbox", "Dev Box", "", ""), sig) {
		t.Fatal("metadata signature accepted without platform and version")
	}
	if Verify(pub, RegisterMessage("devbox", "windows/amd64", 0), sig) {
		t.Fatal("metadata signature doubled as a registration proof")
	}
	shifted := Sign(priv, HostMetadataMessage("a", "b", "c|d", "e"))
	if Verify(pub, HostMetadataMessage("a", "b|c", "d", "e"), shifted) {
		t.Fatal("length prefixes did not separate metadata fields")
	}
}

func TestFieldBoundariesCannotBeShifted(t *testing.T) {
	priv := PrivateKeyFromSecret("host-secret")
	pub := priv.Public().(ed25519.PublicKey)
	sig := Sign(priv, KeepaliveMessage("a", "b:c", "nonce"))
	if Verify(pub, KeepaliveMessage("a:b", "c", "nonce"), sig) {
		t.Fatal("length prefixes did not separate fields")
	}
}

func TestServerBinding(t *testing.T) {
	server, err := GenerateServer()
	if err != nil {
		t.Fatal(err)
	}
	host := PrivateKeyFromSecret("host-secret")
	hostPub := host.Public().(ed25519.PublicKey)
	binding, err := server.SignHostBinding("devbox", hostPub, "AB12", time.Unix(1700000000, 0))
	if err != nil {
		t.Fatal(err)
	}
	got, err := VerifyHostBinding(binding, server.PublicKeyText())
	if err != nil {
		t.Fatal(err)
	}
	if got.ID != "devbox" || got.Fingerprint != "AB12" || got.PublicKey != PublicKeyText(hostPub) {
		t.Fatalf("binding = %+v", got)
	}
	other, _ := GenerateServer()
	if _, err := VerifyHostBinding(binding, other.PublicKeyText()); err == nil {
		t.Fatal("binding verified with the wrong server key")
	}
	if _, err := VerifyHostBinding("x"+binding, server.PublicKeyText()); err == nil {
		t.Fatal("tampered binding verified")
	}
}

func TestSoftwareSignature(t *testing.T) {
	server, err := GenerateServer()
	if err != nil {
		t.Fatal(err)
	}
	sig, err := server.SignSoftware("2.1.0", "https://downloads.example.com/software/chast-2.1.0.exe", "ab12", 4096)
	if err != nil {
		t.Fatal(err)
	}
	pub, err := ParsePublicKey(server.PublicKeyText())
	if err != nil {
		t.Fatal(err)
	}
	message := SoftwareMessage("2.1.0", "https://downloads.example.com/software/chast-2.1.0.exe", "ab12", 4096)
	if !Verify(pub, message, sig) {
		t.Fatal("software signature did not verify")
	}
	tampered := SoftwareMessage("2.1.1", "https://downloads.example.com/software/chast-2.1.0.exe", "ab12", 4096)
	if Verify(pub, tampered, sig) {
		t.Fatal("signature covered the wrong version")
	}
	if _, err := server.SignSoftware("", "https://example.com/x", "ab12", 1); err == nil {
		t.Fatal("empty version was signed")
	}
	if _, err := server.SignSoftware("2.1.0", "https://example.com/x", "ab12", 0); err == nil {
		t.Fatal("zero size was signed")
	}
	var missing *Server
	if _, err := missing.SignSoftware("2.1.0", "https://example.com/x", "ab12", 1); err == nil {
		t.Fatal("nil identity signed a notice")
	}
}

func TestLoadOrCreateServerPersistsSeed(t *testing.T) {
	path := filepath.Join(t.TempDir(), "server-identity")
	first, err := LoadOrCreateServer(path)
	if err != nil {
		t.Fatal(err)
	}
	second, err := LoadOrCreateServer(path)
	if err != nil {
		t.Fatal(err)
	}
	if first.PublicKeyText() != second.PublicKeyText() {
		t.Fatal("server identity changed after reload")
	}
	info, err := os.Stat(path)
	if err != nil {
		t.Fatal(err)
	}
	if runtime.GOOS != "windows" && info.Mode().Perm()&0o077 != 0 {
		t.Fatalf("identity file permissions = %o, want owner-only", info.Mode().Perm())
	}
}

func TestParsePublisherKeysAcceptsRotationSet(t *testing.T) {
	first, err := GenerateServer()
	if err != nil {
		t.Fatal(err)
	}
	second, err := GenerateServer()
	if err != nil {
		t.Fatal(err)
	}
	keys, err := ParsePublisherKeys([]string{
		"  " + first.PublicKeyText() + "  ",
		"",
		second.PublicKeyText(),
	})
	if err != nil {
		t.Fatal(err)
	}
	if len(keys) != 2 {
		t.Fatalf("parsed %d keys, want 2", len(keys))
	}
	for i, server := range []*Server{first, second} {
		wantID, err := PublisherKeyID(server.PublicKeyText())
		if err != nil {
			t.Fatal(err)
		}
		if keys[i].KeyID != wantID {
			t.Fatalf("key %d id = %q, want %q", i, keys[i].KeyID, wantID)
		}
		if keys[i].Text != server.PublicKeyText() {
			t.Fatalf("key %d text = %q, want the canonical text", i, keys[i].Text)
		}
	}
}

func TestParsePublisherKeysRejectsAmbiguousOrOversizedSet(t *testing.T) {
	server, err := GenerateServer()
	if err != nil {
		t.Fatal(err)
	}
	if _, err := ParsePublisherKeys([]string{server.PublicKeyText(), server.PublicKeyText()}); err == nil {
		t.Fatal("duplicate publisher keys were accepted")
	}
	if _, err := ParsePublisherKeys([]string{"not-a-key"}); err == nil {
		t.Fatal("an invalid publisher key was accepted")
	}
	var many []string
	for i := 0; i <= 8; i++ {
		next, err := GenerateServer()
		if err != nil {
			t.Fatal(err)
		}
		many = append(many, next.PublicKeyText())
	}
	if _, err := ParsePublisherKeys(many); err == nil {
		t.Fatal("more than eight publisher keys were accepted")
	}
}
