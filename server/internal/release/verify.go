package release

import (
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strings"

	"github.com/ltpara/ds-chcast/server/internal/identity"
)

const (
	MaxManifestBytes  = 16 * 1024
	MaxSignatureBytes = 512
)

// ReadManifest reads a bounded conventional manifest. A download directory is
// untrusted input, so the verifier must not allocate whatever size it names.
func ReadManifest(path string) ([]byte, error) {
	return readBounded(path, MaxManifestBytes)
}

// ReadSignature reads a bounded detached signature and trims its trailing
// newline, matching the signer's output.
func ReadSignature(path string) (string, error) {
	raw, err := readBounded(path, MaxSignatureBytes)
	if err != nil {
		return "", err
	}
	return strings.TrimSpace(string(raw)), nil
}

func readBounded(path string, maximum int64) ([]byte, error) {
	file, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	defer file.Close()
	info, err := file.Stat()
	if err != nil {
		return nil, err
	}
	if !info.Mode().IsRegular() {
		return nil, fmt.Errorf("%s is not a regular file", path)
	}
	if info.Size() <= 0 || info.Size() > maximum {
		return nil, fmt.Errorf("%s is outside the accepted size range (1..%d bytes)", path, maximum)
	}
	raw := make([]byte, info.Size())
	if _, err := io.ReadFull(file, raw); err != nil {
		return nil, err
	}
	var extra [1]byte
	if n, err := file.Read(extra[:]); n != 0 {
		return nil, fmt.Errorf("%s grew while it was being read", path)
	} else if err != nil && !errors.Is(err, io.EOF) {
		return nil, err
	}
	return raw, nil
}

// VerifyArtifactFile proves that one file is exactly the release named by a
// signed manifest and that the manifest was signed by a pinned publisher key.
// The installed host applies the same checks in C++; this is the offline
// verifier a user can run against a downloaded installer.
func VerifyArtifactFile(path string, encoded []byte, signature string,
	keys []identity.PublisherKey) (Manifest, error) {
	file, err := os.Open(path)
	if err != nil {
		return Manifest{}, err
	}
	defer file.Close()
	return VerifyArtifact(file, path, encoded, signature, keys)
}

// VerifyArtifact proves that an already-open file is exactly the release named
// by a signed manifest. Callers that read the file afterwards must keep using
// this handle: verifying a path and then reopening it leaves a window where
// the installer can be renamed and replaced between the two opens.
// displayName supplies the expected base name and error messages.
func VerifyArtifact(file *os.File, displayName string, encoded []byte, signature string,
	keys []identity.PublisherKey) (Manifest, error) {
	if len(encoded) > MaxManifestBytes {
		return Manifest{}, fmt.Errorf("manifest is larger than %d bytes", MaxManifestBytes)
	}
	if len(signature) > MaxSignatureBytes {
		return Manifest{}, fmt.Errorf("signature is larger than %d bytes", MaxSignatureBytes)
	}
	manifest, err := Parse(encoded)
	if err != nil {
		return Manifest{}, err
	}
	if len(keys) == 0 {
		return Manifest{}, errors.New("release verification needs at least one pinned publisher key")
	}
	var signer *identity.PublisherKey
	for i := range keys {
		if strings.EqualFold(manifest.KeyID, keys[i].KeyID) {
			signer = &keys[i]
			break
		}
	}
	if signer == nil {
		return Manifest{}, fmt.Errorf("manifest key id %q does not match any pinned key", manifest.KeyID)
	}
	if !identity.Verify(signer.Public, encoded, signature) {
		return Manifest{}, errors.New("release manifest signature is invalid")
	}

	info, err := file.Stat()
	if err != nil {
		return Manifest{}, err
	}
	if !info.Mode().IsRegular() {
		return Manifest{}, fmt.Errorf("%s is not a regular file", displayName)
	}
	if info.Size() > MaxArtifactBytes {
		return Manifest{}, fmt.Errorf("artifact is larger than %d bytes", int64(MaxArtifactBytes))
	}
	// Windows file names are case-insensitive, matching the host's _wcsicmp.
	if base := filepath.Base(displayName); !strings.EqualFold(base, manifest.Name) {
		return Manifest{}, fmt.Errorf("manifest names %q but the artifact is %q", manifest.Name, base)
	}
	if info.Size() != manifest.Size {
		return Manifest{}, fmt.Errorf("artifact size %d does not match the manifest size %d", info.Size(), manifest.Size)
	}
	sum := sha256.New()
	if _, err := io.Copy(sum, io.NewSectionReader(file, 0, info.Size())); err != nil {
		return Manifest{}, err
	}
	digest := hex.EncodeToString(sum.Sum(nil))
	if digest != manifest.SHA256 {
		return Manifest{}, fmt.Errorf("artifact SHA-256 %s does not match the manifest", digest)
	}
	return manifest, nil
}
