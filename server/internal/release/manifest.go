// Package release defines the canonical, project-owned release manifest that
// the installed Windows host verifies before staging its elevated helper. The
// manifest is signed with the publisher Ed25519 key; no public CA is involved.
package release

import (
	"crypto/ed25519"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"strconv"
	"strings"

	"github.com/ltpara/ds-chcast/server/internal/identity"
)

const (
	Magic         = "chast-release-manifest-v1"
	ManifestName  = "chast-release.manifest"
	SignatureName = "chast-release.manifest.sig"
	// InstallerManifestSuffix is used beside a single-file installer.
	// It must not be ".manifest": Windows loads "<exe>.manifest" as an
	// external application manifest, which would corrupt startup.
	InstallerManifestSuffix  = ".release-manifest"
	InstallerSignatureSuffix = ".release-manifest.sig"
	// MaxArtifactBytes matches the host's staging limit.
	MaxArtifactBytes = 512 * 1024 * 1024
)

// Manifest is the complete signed identity of one release executable.
type Manifest struct {
	KeyID   string
	Name    string
	Version string
	Size    int64
	SHA256  string
	BuildID string
}

func validName(value string) bool {
	if value == "" || len(value) > 128 || value == "." || value == ".." {
		return false
	}
	for i, r := range value {
		switch {
		case r >= 'a' && r <= 'z', r >= 'A' && r <= 'Z', r >= '0' && r <= '9':
		case r == '.' || r == '_' || r == '-':
			if i == 0 {
				return false
			}
		default:
			return false
		}
	}
	return true
}

func validText(value string, extra string) bool {
	if value == "" || len(value) > 128 {
		return false
	}
	for _, r := range value {
		switch {
		case r >= 'a' && r <= 'z', r >= 'A' && r <= 'Z', r >= '0' && r <= '9':
		case r == '.' || r == '_' || r == '-' || strings.ContainsRune(extra, r):
		default:
			return false
		}
	}
	return true
}

func validLowerHex(value string, length int) bool {
	if len(value) != length {
		return false
	}
	for _, r := range value {
		if !((r >= '0' && r <= '9') || (r >= 'a' && r <= 'f')) {
			return false
		}
	}
	return true
}

// Encode validates and returns the exact canonical bytes covered by the
// publisher signature.
func Encode(m Manifest) ([]byte, error) {
	if !validLowerHex(m.KeyID, 16) {
		return nil, errors.New("manifest key id must be 16 lowercase hexadecimal characters")
	}
	if !validName(m.Name) {
		return nil, fmt.Errorf("manifest name %q is not a portable file name", m.Name)
	}
	if !validText(m.Version, "+") {
		return nil, fmt.Errorf("manifest version %q is invalid", m.Version)
	}
	if m.Size <= 0 || m.Size > MaxArtifactBytes {
		return nil, errors.New("manifest size is outside the accepted range")
	}
	if !validLowerHex(m.SHA256, 64) {
		return nil, errors.New("manifest sha256 must be 64 lowercase hexadecimal characters")
	}
	if !validText(m.BuildID, "+:") {
		return nil, fmt.Errorf("manifest build id %q is invalid", m.BuildID)
	}
	return []byte(fmt.Sprintf(
		"%s\nkey_id=%s\nname=%s\nversion=%s\nsize=%d\nsha256=%s\nbuild_id=%s\n",
		Magic, m.KeyID, m.Name, m.Version, m.Size, m.SHA256, m.BuildID)), nil
}

// Parse accepts only the canonical field order and line endings.
func Parse(encoded []byte) (Manifest, error) {
	if len(encoded) == 0 || encoded[len(encoded)-1] != '\n' {
		return Manifest{}, errors.New("manifest must end with a newline")
	}
	lines := strings.Split(string(encoded), "\n")
	if len(lines) != 8 || lines[7] != "" {
		return Manifest{}, errors.New("manifest has an unexpected field count")
	}
	if lines[0] != Magic {
		return Manifest{}, errors.New("manifest has an unsupported version")
	}
	read := func(index int, prefix string) (string, error) {
		if !strings.HasPrefix(lines[index], prefix) {
			return "", fmt.Errorf("manifest line %d must start with %q", index+1, prefix)
		}
		return strings.TrimPrefix(lines[index], prefix), nil
	}
	var m Manifest
	var err error
	if m.KeyID, err = read(1, "key_id="); err != nil {
		return Manifest{}, err
	}
	if m.Name, err = read(2, "name="); err != nil {
		return Manifest{}, err
	}
	if m.Version, err = read(3, "version="); err != nil {
		return Manifest{}, err
	}
	sizeText, err := read(4, "size=")
	if err != nil {
		return Manifest{}, err
	}
	if m.SHA256, err = read(5, "sha256="); err != nil {
		return Manifest{}, err
	}
	if m.BuildID, err = read(6, "build_id="); err != nil {
		return Manifest{}, err
	}
	size, err := strconv.ParseInt(sizeText, 10, 64)
	if err != nil || size <= 0 || strconv.FormatInt(size, 10) != sizeText {
		return Manifest{}, errors.New("manifest size is not canonical")
	}
	m.Size = size
	return m, verifyFields(m)
}

func verifyFields(m Manifest) error {
	if _, err := Encode(m); err != nil {
		return err
	}
	return nil
}

// Sign returns the unpadded base64url Ed25519 signature over the manifest.
func Sign(priv ed25519.PrivateKey, manifest []byte) (string, error) {
	if len(priv) != ed25519.PrivateKeySize {
		return "", errors.New("publisher private key must be a 64-byte Ed25519 key")
	}
	return identity.Sign(priv, manifest), nil
}

// Verify checks a manifest signature against a pinned publisher public key.
func Verify(publicKeyText string, manifest []byte, signature string) error {
	publicKey, err := identity.ParsePublicKey(publicKeyText)
	if err != nil {
		return err
	}
	if !identity.Verify(publicKey, manifest, signature) {
		return errors.New("release manifest signature is invalid")
	}
	return nil
}

// KeyID derives the pin identifier used in the manifest.
func KeyID(publicKeyText string) (string, error) {
	return identity.PublisherKeyID(publicKeyText)
}

// Digest returns the lowercase SHA-256 of an artifact.
func Digest(data []byte) string {
	sum := sha256.Sum256(data)
	return hex.EncodeToString(sum[:])
}
