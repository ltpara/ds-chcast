package release

import (
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strings"

	"github.com/ltpara/ds-chcast/server/internal/identity"
)

const (
	RecordSchema     = "chast-release-record-v1"
	MaxRecordBytes   = 64 * 1024
	MaxRecordEntries = 32
)

// ReadRecord reads a bounded release record.
func ReadRecord(path string) ([]byte, error) {
	return readBounded(path, MaxRecordBytes)
}

// RecordArtifact describes one distributed file. Manifest and Signature are
// base names resolved beside the record, so the whole bundle stays portable.
type RecordArtifact struct {
	Name      string `json:"name"`
	Size      int64  `json:"size"`
	SHA256    string `json:"sha256"`
	Manifest  string `json:"manifest"`
	Signature string `json:"signature"`
}

// Record is the machine-readable publication index. It is signed with the
// publisher key so a downloaded record cannot silently redirect verification
// to a different key or artifact.
type Record struct {
	Schema             string           `json:"schema"`
	Version            string           `json:"version"`
	BuildID            string           `json:"build_id"`
	PublisherKeyID     string           `json:"publisher_key_id"`
	PublisherPublicKey string           `json:"publisher_public_key"`
	Artifacts          []RecordArtifact `json:"artifacts"`
}

func (r Record) validate() error {
	if r.Schema != RecordSchema {
		return fmt.Errorf("unsupported release record schema %q", r.Schema)
	}
	if !validText(r.Version, "+") {
		return fmt.Errorf("release record version %q is invalid", r.Version)
	}
	if !validText(r.BuildID, "+:") {
		return fmt.Errorf("release record build id %q is invalid", r.BuildID)
	}
	if !validLowerHex(r.PublisherKeyID, 16) {
		return errors.New("release record publisher key id is invalid")
	}
	derived, err := KeyID(r.PublisherPublicKey)
	if err != nil {
		return err
	}
	if derived != r.PublisherKeyID {
		return errors.New("release record publisher key id is not derived from its public key")
	}
	if len(r.Artifacts) == 0 || len(r.Artifacts) > MaxRecordEntries {
		return fmt.Errorf("release record must list 1..%d artifacts", MaxRecordEntries)
	}
	seen := make(map[string]struct{}, len(r.Artifacts))
	for _, artifact := range r.Artifacts {
		if !validName(artifact.Name) {
			return fmt.Errorf("release record artifact name %q is invalid", artifact.Name)
		}
		if _, duplicate := seen[strings.ToLower(artifact.Name)]; duplicate {
			return fmt.Errorf("release record repeats artifact %q", artifact.Name)
		}
		seen[strings.ToLower(artifact.Name)] = struct{}{}
		if artifact.Size <= 0 || artifact.Size > MaxArtifactBytes {
			return fmt.Errorf("release record artifact %q has an invalid size", artifact.Name)
		}
		if !validLowerHex(artifact.SHA256, 64) {
			return fmt.Errorf("release record artifact %q has an invalid sha256", artifact.Name)
		}
		if !validName(artifact.Manifest) || !validName(artifact.Signature) {
			return fmt.Errorf("release record artifact %q has invalid metadata names", artifact.Name)
		}
	}
	return nil
}

// EncodeRecord returns the canonical bytes covered by the signature.
func EncodeRecord(record Record) ([]byte, error) {
	if err := record.validate(); err != nil {
		return nil, err
	}
	raw, err := json.MarshalIndent(record, "", "  ")
	if err != nil {
		return nil, err
	}
	return append(raw, '\n'), nil
}

// ParseRecord accepts only the canonical encoding, so whitespace or field
// reordering cannot create two signed representations of one release.
func ParseRecord(encoded []byte) (Record, error) {
	if len(encoded) == 0 || len(encoded) > MaxRecordBytes {
		return Record{}, errors.New("release record size is invalid")
	}
	decoder := json.NewDecoder(bytes.NewReader(encoded))
	decoder.DisallowUnknownFields()
	var record Record
	if err := decoder.Decode(&record); err != nil {
		return Record{}, fmt.Errorf("parse release record: %w", err)
	}
	var trailing any
	if err := decoder.Decode(&trailing); !errors.Is(err, io.EOF) {
		return Record{}, errors.New("release record has trailing data")
	}
	if err := record.validate(); err != nil {
		return Record{}, err
	}
	canonical, err := EncodeRecord(record)
	if err != nil {
		return Record{}, err
	}
	if !bytes.Equal(canonical, encoded) {
		return Record{}, errors.New("release record is not canonical")
	}
	return record, nil
}

// SignRecord signs the canonical record bytes with the publisher key.
func SignRecord(publisher *identity.Server, encoded []byte) (string, error) {
	if publisher == nil {
		return "", errors.New("release record needs a publisher identity")
	}
	if _, err := ParseRecord(encoded); err != nil {
		return "", err
	}
	return publisher.SignPayload(encoded)
}

// VerifyRecord checks the record signature against the pinned key set, then
// verifies every listed artifact and its manifest. Paths are resolved beside
// the record, never from paths embedded in the record itself.
func VerifyRecord(recordPath string, encoded []byte, signature string,
	pins []identity.PublisherKey) (Record, error) {
	if len(encoded) > MaxRecordBytes {
		return Record{}, fmt.Errorf("release record is larger than %d bytes", MaxRecordBytes)
	}
	if len(signature) > MaxSignatureBytes {
		return Record{}, fmt.Errorf("release record signature is larger than %d bytes", MaxSignatureBytes)
	}
	record, err := ParseRecord(encoded)
	if err != nil {
		return Record{}, err
	}
	if len(pins) == 0 {
		return Record{}, errors.New("release record verification needs at least one pinned publisher key")
	}
	var signer *identity.PublisherKey
	for i := range pins {
		if strings.EqualFold(record.PublisherKeyID, pins[i].KeyID) {
			signer = &pins[i]
			break
		}
	}
	if signer == nil {
		return Record{}, fmt.Errorf("release record key id %q does not match any pinned key", record.PublisherKeyID)
	}
	if signer.Text != record.PublisherPublicKey {
		return Record{}, errors.New("release record publisher key does not match the pinned key")
	}
	if !identity.Verify(signer.Public, encoded, signature) {
		return Record{}, errors.New("release record signature is invalid")
	}

	directory := filepath.Dir(recordPath)
	for _, artifact := range record.Artifacts {
		manifest, err := ReadManifest(filepath.Join(directory, artifact.Manifest))
		if err != nil {
			return Record{}, fmt.Errorf("%s: %w", artifact.Name, err)
		}
		manifestSignature, err := ReadSignature(filepath.Join(directory, artifact.Signature))
		if err != nil {
			return Record{}, fmt.Errorf("%s: %w", artifact.Name, err)
		}
		verified, err := VerifyArtifactFile(filepath.Join(directory, artifact.Name),
			manifest, manifestSignature, pins)
		if err != nil {
			return Record{}, fmt.Errorf("%s: %w", artifact.Name, err)
		}
		if verified.Size != artifact.Size || verified.SHA256 != artifact.SHA256 {
			return Record{}, fmt.Errorf("release record metadata for %s does not match its manifest", artifact.Name)
		}
	}
	return record, nil
}

// BuildRecord assembles and self-checks a record for artifacts whose manifests
// are already signed. It returns the canonical encoded bytes.
func BuildRecord(version, buildID string, publisher *identity.Server,
	artifacts []RecordArtifact) ([]byte, error) {
	if publisher == nil {
		return nil, errors.New("release record needs a publisher identity")
	}
	keyID, err := KeyID(publisher.PublicKeyText())
	if err != nil {
		return nil, err
	}
	return EncodeRecord(Record{
		Schema:             RecordSchema,
		Version:            version,
		BuildID:            buildID,
		PublisherKeyID:     keyID,
		PublisherPublicKey: publisher.PublicKeyText(),
		Artifacts:          artifacts,
	})
}

// RecordArtifactFor reads a file and its signed manifest, proving both before
// listing them in a record.
func RecordArtifactFor(artifactPath, manifestPath string,
	publisher *identity.Server) (RecordArtifact, error) {
	if publisher == nil {
		return RecordArtifact{}, errors.New("release record needs a publisher identity")
	}
	encoded, err := ReadManifest(manifestPath)
	if err != nil {
		return RecordArtifact{}, err
	}
	signature, err := ReadSignature(manifestPath + ".sig")
	if err != nil {
		return RecordArtifact{}, err
	}
	pins, err := identity.ParsePublisherKeys([]string{publisher.PublicKeyText()})
	if err != nil {
		return RecordArtifact{}, err
	}
	manifest, err := VerifyArtifactFile(artifactPath, encoded, signature, pins)
	if err != nil {
		return RecordArtifact{}, err
	}
	return RecordArtifact{
		Name:      manifest.Name,
		Size:      manifest.Size,
		SHA256:    manifest.SHA256,
		Manifest:  filepath.Base(manifestPath),
		Signature: filepath.Base(manifestPath) + ".sig",
	}, nil
}

// WriteRecord writes the record and its detached signature atomically.
func WriteRecord(path string, encoded []byte, signature string) error {
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		return err
	}
	if err := writeAtomic(path+".sig", []byte(signature+"\n")); err != nil {
		return err
	}
	return writeAtomic(path, encoded)
}

func writeAtomic(path string, data []byte) error {
	dir := filepath.Dir(path)
	temp, err := os.CreateTemp(dir, ".chast-record-*")
	if err != nil {
		return err
	}
	tempName := temp.Name()
	remove := true
	defer func() {
		if remove {
			os.Remove(tempName)
		}
	}()
	if _, err := temp.Write(data); err != nil {
		temp.Close()
		return err
	}
	if err := temp.Sync(); err != nil {
		temp.Close()
		return err
	}
	if err := temp.Close(); err != nil {
		return err
	}
	if err := os.Rename(tempName, path); err != nil {
		// Windows does not replace an existing file on rename.
		if removeErr := os.Remove(path); removeErr != nil && !errors.Is(removeErr, os.ErrNotExist) {
			return err
		}
		if err := os.Rename(tempName, path); err != nil {
			return err
		}
	}
	remove = false
	return nil
}
