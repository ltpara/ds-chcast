package release

import (
	"os"
	"path/filepath"
	"strings"
	"testing"

	"github.com/ltpara/ds-chcast/server/internal/identity"
)

func writeSignedArtifact(t *testing.T, dir, name string, body []byte,
	publisher *identity.Server) (artifact, manifest string) {
	t.Helper()
	artifact = filepath.Join(dir, name)
	if err := os.WriteFile(artifact, body, 0o644); err != nil {
		t.Fatal(err)
	}
	keyID, err := identity.PublisherKeyID(publisher.PublicKeyText())
	if err != nil {
		t.Fatal(err)
	}
	encoded, err := Encode(Manifest{
		KeyID:   keyID,
		Name:    name,
		Version: "0.2.0",
		Size:    int64(len(body)),
		SHA256:  Digest(body),
		BuildID: "record-ci",
	})
	if err != nil {
		t.Fatal(err)
	}
	manifest = artifact + InstallerManifestSuffix
	signature, err := publisher.SignReleaseManifest(encoded)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(manifest, encoded, 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(manifest+".sig", []byte(signature+"\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	return artifact, manifest
}

func TestRecordRoundTripAndArtifactChecks(t *testing.T) {
	dir := t.TempDir()
	publisher, err := identity.GenerateServer()
	if err != nil {
		t.Fatal(err)
	}
	artifact, manifest := writeSignedArtifact(t, dir,
		"chast-0.2.0-setup.exe", []byte("installer record body"), publisher)
	entry, err := RecordArtifactFor(artifact, manifest, publisher)
	if err != nil {
		t.Fatal(err)
	}
	encoded, err := BuildRecord("0.2.0", "record-ci", publisher,
		[]RecordArtifact{entry})
	if err != nil {
		t.Fatal(err)
	}
	signature, err := SignRecord(publisher, encoded)
	if err != nil {
		t.Fatal(err)
	}
	recordPath := filepath.Join(dir, "chast-0.2.0-release.json")
	if err := WriteRecord(recordPath, encoded, signature); err != nil {
		t.Fatal(err)
	}
	raw, err := ReadRecord(recordPath)
	if err != nil {
		t.Fatal(err)
	}
	recordSignature, err := ReadSignature(recordPath + ".sig")
	if err != nil {
		t.Fatal(err)
	}
	pins, err := identity.ParsePublisherKeys([]string{publisher.PublicKeyText()})
	if err != nil {
		t.Fatal(err)
	}
	record, err := VerifyRecord(recordPath, raw, recordSignature, pins)
	if err != nil {
		t.Fatalf("VerifyRecord: %v", err)
	}
	if record.Version != "0.2.0" || record.BuildID != "record-ci" ||
		len(record.Artifacts) != 1 {
		t.Fatalf("record = %+v", record)
	}
}

func TestRecordRejectsTamperingAndWrongPins(t *testing.T) {
	dir := t.TempDir()
	publisher, err := identity.GenerateServer()
	if err != nil {
		t.Fatal(err)
	}
	outsider, err := identity.GenerateServer()
	if err != nil {
		t.Fatal(err)
	}
	artifact, manifest := writeSignedArtifact(t, dir,
		"chast-0.2.0-setup.exe", []byte("installer record body"), publisher)
	entry, err := RecordArtifactFor(artifact, manifest, publisher)
	if err != nil {
		t.Fatal(err)
	}
	encoded, err := BuildRecord("0.2.0", "record-ci", publisher,
		[]RecordArtifact{entry})
	if err != nil {
		t.Fatal(err)
	}
	signature, err := SignRecord(publisher, encoded)
	if err != nil {
		t.Fatal(err)
	}
	recordPath := filepath.Join(dir, "chast-0.2.0-release.json")
	pins, err := identity.ParsePublisherKeys([]string{publisher.PublicKeyText()})
	if err != nil {
		t.Fatal(err)
	}
	outsiderPins, err := identity.ParsePublisherKeys([]string{outsider.PublicKeyText()})
	if err != nil {
		t.Fatal(err)
	}

	t.Run("wrong pin", func(t *testing.T) {
		if _, err := VerifyRecord(recordPath, encoded, signature, outsiderPins); err == nil ||
			!strings.Contains(err.Error(), "does not match any pinned key") {
			t.Fatalf("wrong pin = %v", err)
		}
	})
	t.Run("changed record", func(t *testing.T) {
		changed := append([]byte(nil), encoded...)
		changed[len(changed)-3] ^= 0x01
		if _, err := VerifyRecord(recordPath, changed, signature, pins); err == nil {
			t.Fatal("changed record verified")
		}
	})
	t.Run("non-canonical record", func(t *testing.T) {
		spaced := append([]byte(nil), encoded...)
		spaced = append(spaced, '\n')
		if _, err := VerifyRecord(recordPath, spaced, signature, pins); err == nil ||
			!strings.Contains(err.Error(), "not canonical") {
			t.Fatalf("non-canonical record = %v", err)
		}
	})
	t.Run("changed artifact", func(t *testing.T) {
		if err := os.WriteFile(artifact, []byte("changed body"), 0o644); err != nil {
			t.Fatal(err)
		}
		if _, err := VerifyRecord(recordPath, encoded, signature, pins); err == nil {
			t.Fatal("changed artifact verified")
		}
	})
}

func TestRecordRejectsKeyIdNotDerivedFromKey(t *testing.T) {
	publisher, err := identity.GenerateServer()
	if err != nil {
		t.Fatal(err)
	}
	_, err = EncodeRecord(Record{
		Schema:             RecordSchema,
		Version:            "0.2.0",
		BuildID:            "ci",
		PublisherKeyID:     "0123456789abcdef",
		PublisherPublicKey: publisher.PublicKeyText(),
		Artifacts: []RecordArtifact{{
			Name:      "chast-0.2.0-setup.exe",
			Size:      10,
			SHA256:    strings.Repeat("a", 64),
			Manifest:  "chast-0.2.0-setup.exe.release-manifest",
			Signature: "chast-0.2.0-setup.exe.release-manifest.sig",
		}},
	})
	if err == nil || !strings.Contains(err.Error(), "not derived") {
		t.Fatalf("mismatched record key = %v", err)
	}
}
