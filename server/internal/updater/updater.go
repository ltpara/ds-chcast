// Package updater stages a server-advertised release on the host. The notice
// is signed with the server identity and binds the version, download URL,
// SHA-256 and size, so an agent that pins the server key can reject both a
// swapped notice and a swapped binary. Nothing here executes anything until
// the digest matches; Launch is a separate step so a caller can stage first.
package updater

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"net/http"
	"net/url"
	"os"
	"path"
	"path/filepath"
	"strings"
	"time"

	"github.com/ltpara/ds-chcast/server/internal/identity"
	"github.com/ltpara/ds-chcast/server/internal/release"
)

// MaxSize caps a staged release. The server refuses to advertise larger files
// and the agent refuses to write one even if the notice is forged.
const MaxSize = 512 << 20

// Notice is the subset of the server's software update reply needed to stage
// a release.
type Notice struct {
	Version   string
	URL       string
	SHA256    string
	Size      int64
	Signature string
	// PublisherKeyID and PublisherSignature are the publisher's detached
	// signature over the same release. They are a second trust root: the
	// server signature alone only proves what the rendezvous server chose to
	// advertise.
	PublisherKeyID     string
	PublisherSignature string
}

// Complete reports whether the server hosted the file itself and signed the
// notice. A notice without a digest can still be shown to an operator, but it
// cannot be verified before running.
func (n Notice) Complete() bool {
	return n.SHA256 != "" && n.Size > 0 && n.Signature != ""
}

// PublisherComplete reports whether the notice carries a publisher signature.
func (n Notice) PublisherComplete() bool {
	return n.PublisherKeyID != "" && n.PublisherSignature != ""
}

// VerifyPublisher checks the publisher's detached signature against a pinned
// set of publisher keys. Multiple keys are supported so a release signed with
// the next key can be rolled out while the previous key is still trusted.
// Pinning any key makes the check mandatory: a notice without a publisher
// signature is rejected instead of silently downgraded.
func VerifyPublisher(n Notice, publisherPublicKeys ...string) error {
	if !n.PublisherComplete() {
		return errors.New("the update notice carries no publisher signature")
	}
	keys, err := identity.ParsePublisherKeys(publisherPublicKeys)
	if err != nil {
		return err
	}
	if len(keys) == 0 {
		return errors.New("publisher verification needs a pinned publisher key")
	}
	for _, key := range keys {
		if !strings.EqualFold(n.PublisherKeyID, key.KeyID) {
			continue
		}
		if identity.Verify(key.Public, identity.PublisherSoftwareMessage(key.KeyID, n.Version, n.URL,
			n.SHA256, n.Size), n.PublisherSignature) {
			return nil
		}
		return errors.New("publisher signature was not accepted")
	}
	return errors.New("publisher key id does not match any pinned key")
}

// Verify checks the notice signature against the pinned server key.
func Verify(n Notice, serverPublicKey string) error {
	if strings.TrimSpace(serverPublicKey) == "" {
		return errors.New("automatic update needs a pinned server key")
	}
	pub, err := identity.ParsePublicKey(serverPublicKey)
	if err != nil {
		return err
	}
	if !n.Complete() {
		return errors.New("the update notice carries no digest; the server does not host the file")
	}
	if n.Size > MaxSize {
		return fmt.Errorf("release size %d exceeds the %d byte limit", n.Size, int64(MaxSize))
	}
	if _, err := downloadName(n.URL); err != nil {
		return err
	}
	if !identity.Verify(pub, identity.SoftwareMessage(n.Version, n.URL, n.SHA256, n.Size), n.Signature) {
		return errors.New("update notice signature was not accepted")
	}
	return nil
}

// Fetch downloads the advertised release into dir and returns its path. The
// body is streamed once, capped at the advertised size plus one byte, and the
// digest is checked before the file is renamed into place; a failed download
// never leaves a partial file behind.
func Fetch(ctx context.Context, client *http.Client, n Notice, dir string) (string, error) {
	if n.SHA256 == "" {
		return "", errors.New("the update notice carries no digest")
	}
	if n.Size <= 0 || n.Size > MaxSize {
		return "", fmt.Errorf("release size %d is outside 1..%d", n.Size, int64(MaxSize))
	}
	name, err := downloadName(n.URL)
	if err != nil {
		return "", err
	}
	if strings.TrimSpace(dir) == "" {
		dir = defaultStagingDir()
	}
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return "", err
	}
	if client == nil {
		client = &http.Client{Timeout: 10 * time.Minute}
	}
	req, err := http.NewRequestWithContext(ctx, http.MethodGet, n.URL, nil)
	if err != nil {
		return "", err
	}
	resp, err := client.Do(req)
	if err != nil {
		return "", err
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		return "", fmt.Errorf("download answered %s", resp.Status)
	}
	tmp, err := os.CreateTemp(dir, ".chast-update-*.part")
	if err != nil {
		return "", err
	}
	tmpName := tmp.Name()
	cleanup := func() {
		tmp.Close()
		os.Remove(tmpName)
	}
	digest := sha256.New()
	written, err := io.Copy(io.MultiWriter(tmp, digest), io.LimitReader(resp.Body, n.Size+1))
	if err != nil {
		cleanup()
		return "", err
	}
	if written != n.Size {
		cleanup()
		return "", fmt.Errorf("download size %d does not match the advertised %d", written, n.Size)
	}
	got := hex.EncodeToString(digest.Sum(nil))
	if !strings.EqualFold(got, n.SHA256) {
		cleanup()
		return "", fmt.Errorf("download digest %s does not match the advertised %s", got, n.SHA256)
	}
	if err := tmp.Close(); err != nil {
		os.Remove(tmpName)
		return "", err
	}
	final := filepath.Join(dir, name)
	if err := os.Rename(tmpName, final); err != nil {
		// Windows refuses to replace an existing file; a previous run may have
		// staged the same release. Drop that copy once and retry.
		if os.Remove(final) == nil {
			err = os.Rename(tmpName, final)
		}
		if err != nil {
			os.Remove(tmpName)
			return "", err
		}
	}
	return final, nil
}

// VerifyFile re-checks a staged release on disk immediately before it is
// launched or swapped into place. Fetch already hashed the stream it wrote,
// but the path could have been replaced since; a service running from a
// protected install directory must never execute a file another local user
// planted there.
func VerifyFile(path, expectedSHA256 string, expectedSize int64) error {
	if expectedSHA256 == "" {
		return errors.New("the update carries no digest")
	}
	if expectedSize <= 0 || expectedSize > MaxSize {
		return fmt.Errorf("release size %d is outside 1..%d", expectedSize, int64(MaxSize))
	}
	file, err := os.Open(path)
	if err != nil {
		return fmt.Errorf("staged release: %w", err)
	}
	defer file.Close()
	info, err := file.Stat()
	if err != nil {
		return fmt.Errorf("staged release: %w", err)
	}
	if !info.Mode().IsRegular() {
		return errors.New("the staged release is not a regular file")
	}
	if info.Size() != expectedSize {
		return fmt.Errorf("staged size %d does not match the advertised %d", info.Size(), expectedSize)
	}
	digest := sha256.New()
	if _, err := io.Copy(digest, io.LimitReader(file, expectedSize+1)); err != nil {
		return fmt.Errorf("read the staged release: %w", err)
	}
	got := hex.EncodeToString(digest.Sum(nil))
	if !strings.EqualFold(got, expectedSHA256) {
		return fmt.Errorf("staged digest %s does not match the advertised %s", got, expectedSHA256)
	}
	return nil
}

// FetchInstallerSidecars downloads the detached release manifest and signature
// that must sit beside a single-file installer. The files are not trusted by
// this download alone: VerifyInstallerRelease checks the publisher signature
// before the installer is launched.
func FetchInstallerSidecars(ctx context.Context, client *http.Client, installURL,
	artifactPath string) (string, string, error) {
	if strings.TrimSpace(installURL) == "" {
		return "", "", errors.New("installer URL is empty")
	}
	if client == nil {
		client = &http.Client{Timeout: 5 * time.Minute}
	}
	manifestURL, err := appendURLPath(installURL, release.InstallerManifestSuffix)
	if err != nil {
		return "", "", err
	}
	signatureURL, err := appendURLPath(installURL,
		release.InstallerManifestSuffix+".sig")
	if err != nil {
		return "", "", err
	}
	manifestPath := artifactPath + release.InstallerManifestSuffix
	signaturePath := manifestPath + ".sig"

	manifest, err := fetchBounded(ctx, client, manifestURL, release.MaxManifestBytes)
	if err != nil {
		return "", "", fmt.Errorf("download release manifest: %w", err)
	}
	signature, err := fetchBounded(ctx, client, signatureURL, release.MaxSignatureBytes)
	if err != nil {
		return "", "", fmt.Errorf("download release signature: %w", err)
	}
	if err := writeAtomic(manifestPath, manifest, 0o644); err != nil {
		return "", "", fmt.Errorf("stage release manifest: %w", err)
	}
	if err := writeAtomic(signaturePath, signature, 0o644); err != nil {
		os.Remove(manifestPath)
		return "", "", fmt.Errorf("stage release signature: %w", err)
	}
	return manifestPath, signaturePath, nil
}

// VerifyInstallerRelease verifies the staged installer against its detached
// manifest and one of the pinned publisher keys. This mirrors the installer's
// own pre-install check so a bad update is rejected before process launch.
func VerifyInstallerRelease(artifactPath, manifestPath, signaturePath string,
	publisherPublicKeys ...string) (release.Manifest, error) {
	keys, err := identity.ParsePublisherKeys(publisherPublicKeys)
	if err != nil {
		return release.Manifest{}, err
	}
	if len(keys) == 0 {
		return release.Manifest{}, errors.New("installer verification needs a pinned publisher key")
	}
	encoded, err := release.ReadManifest(manifestPath)
	if err != nil {
		return release.Manifest{}, fmt.Errorf("read release manifest: %w", err)
	}
	signature, err := release.ReadSignature(signaturePath)
	if err != nil {
		return release.Manifest{}, fmt.Errorf("read release signature: %w", err)
	}
	return release.VerifyArtifactFile(artifactPath, encoded, signature, keys)
}

func appendURLPath(rawURL, suffix string) (string, error) {
	u, err := url.Parse(strings.TrimSpace(rawURL))
	if err != nil || u.Host == "" || (u.Scheme != "http" && u.Scheme != "https") {
		return "", errors.New("update URL must be an absolute http or https URL")
	}
	if u.User != nil {
		return "", errors.New("update URL must not carry credentials")
	}
	u.Path += suffix
	return u.String(), nil
}

func fetchBounded(ctx context.Context, client *http.Client, rawURL string, maximum int64) ([]byte, error) {
	req, err := http.NewRequestWithContext(ctx, http.MethodGet, rawURL, nil)
	if err != nil {
		return nil, err
	}
	resp, err := client.Do(req)
	if err != nil {
		return nil, err
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		return nil, fmt.Errorf("download answered %s", resp.Status)
	}
	raw, err := io.ReadAll(io.LimitReader(resp.Body, maximum+1))
	if err != nil {
		return nil, err
	}
	if len(raw) == 0 || int64(len(raw)) > maximum {
		return nil, fmt.Errorf("download is outside the accepted size range (1..%d bytes)", maximum)
	}
	return raw, nil
}

func writeAtomic(path string, data []byte, mode os.FileMode) error {
	dir := filepath.Dir(path)
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return err
	}
	temp, err := os.CreateTemp(dir, ".chast-sidecar-*")
	if err != nil {
		return err
	}
	tempName := temp.Name()
	removeTemp := true
	defer func() {
		if removeTemp {
			os.Remove(tempName)
		}
	}()
	if err := temp.Chmod(mode); err != nil {
		temp.Close()
		return err
	}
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
		if os.Remove(path) == nil {
			err = os.Rename(tempName, path)
		}
		if err != nil {
			return err
		}
	}
	removeTemp = false
	return nil
}

// defaultStagingDir keeps the release beside the running executable rather
// than in the shared temp directory. A service installed under Program Files
// is writable only by administrators, while %TEMP% is writable by the local
// user the service must not trust.
func defaultStagingDir() string {
	exe, err := os.Executable()
	if err != nil {
		return os.TempDir()
	}
	return filepath.Join(filepath.Dir(exe), "updates")
}

// downloadName derives the staged file name from the download URL. Only a
// single portable path element is accepted so a hostile notice cannot escape
// the staging directory.
func downloadName(rawURL string) (string, error) {
	u, err := url.Parse(strings.TrimSpace(rawURL))
	if err != nil || u.Host == "" {
		return "", errors.New("update URL must be an absolute http or https URL")
	}
	if u.Scheme != "http" && u.Scheme != "https" {
		return "", errors.New("update URL must be an absolute http or https URL")
	}
	if u.User != nil {
		return "", errors.New("update URL must not carry credentials")
	}
	name := path.Base(u.Path)
	if name == "" || name == "." || name == "/" || len(name) > 128 {
		return "", errors.New("update URL must name a file")
	}
	for i, r := range name {
		switch {
		case r >= 'a' && r <= 'z', r >= 'A' && r <= 'Z', r >= '0' && r <= '9':
		case r == '.' || r == '_' || r == '-':
			if i == 0 {
				return "", errors.New("update URL file name must start with a letter or digit")
			}
		default:
			return "", errors.New("update URL file name must use [A-Za-z0-9._-]")
		}
	}
	return name, nil
}
