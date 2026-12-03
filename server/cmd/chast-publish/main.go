// Command chast-publish signs one release artifact with the publisher's
// Ed25519 key and writes the detached .pubsig sidecar chast-server verifies at
// startup. The private seed is read from a file; it is never accepted on the
// command line or printed.
package main

import (
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"net/url"
	"os"
	"path"
	"path/filepath"
	"strings"

	"github.com/ltpara/ds-chcast/server/internal/identity"
	"github.com/ltpara/ds-chcast/server/internal/release"
	"github.com/ltpara/ds-chcast/server/internal/software"
	"github.com/ltpara/ds-chcast/server/internal/updater"
)

func main() {
	if err := run(os.Args[1:]); err != nil {
		fmt.Fprintln(os.Stderr, "chast-publish:", err)
		os.Exit(1)
	}
}

func run(args []string) error {
	if len(args) > 0 {
		switch args[0] {
		case "manifest":
			return runManifest(args[1:])
		case "verify":
			return runVerify(args[1:])
		case "record":
			return runRecord(args[1:])
		case "verify-record":
			return runVerifyRecord(args[1:])
		case "verify-sidecar":
			return runVerifySidecar(args[1:])
		}
	}
	return runPublish(args)
}

func runPublish(args []string) error {
	fs := flag.NewFlagSet("chast-publish", flag.ExitOnError)
	keyPath := fs.String("key", "", "publisher Ed25519 seed file (base64, 32 bytes)")
	release := fs.String("file", "", "release file to sign")
	version := fs.String("version", "", "release version advertised by chast-server")
	downloadURL := fs.String("url", "", "absolute http(s) download URL of the release")
	out := fs.String("out", "", "sidecar path (default: <file>.pubsig)")
	create := fs.Bool("create", false, "create the key file when it does not exist")
	fs.Parse(args)

	if strings.TrimSpace(*keyPath) == "" {
		return fmt.Errorf("--key is required")
	}
	if strings.TrimSpace(*release) == "" {
		return fmt.Errorf("--file is required")
	}
	if strings.TrimSpace(*version) == "" {
		return fmt.Errorf("--version is required")
	}
	if strings.TrimSpace(*downloadURL) == "" {
		return fmt.Errorf("--url is required")
	}
	if _, err := os.Stat(*keyPath); err != nil {
		if !os.IsNotExist(err) {
			return fmt.Errorf("publisher key %s: %w", *keyPath, err)
		}
		if !*create {
			return fmt.Errorf("publisher key %s does not exist; pass --create to generate it", *keyPath)
		}
	}

	file := filepath.Clean(*release)
	dir := filepath.Dir(file)
	name := filepath.Base(file)
	if !software.ValidName(name) {
		return fmt.Errorf("release file name %q must use [A-Za-z0-9._-]", name)
	}
	u, err := url.Parse(strings.TrimSpace(*downloadURL))
	if err != nil || u.Host == "" || (u.Scheme != "http" && u.Scheme != "https") {
		return fmt.Errorf("--url must be an absolute http or https URL")
	}
	if u.User != nil {
		return fmt.Errorf("--url must not carry credentials")
	}
	if path.Base(u.Path) != name {
		return fmt.Errorf("--url must end with the release file name %q", name)
	}
	artifact, err := software.Load(dir, name)
	if err != nil {
		return err
	}

	publisher, err := identity.LoadOrCreateServer(*keyPath)
	if err != nil {
		return fmt.Errorf("publisher key %s: %w", *keyPath, err)
	}
	publicKey := publisher.PublicKeyText()
	keyID, err := identity.PublisherKeyID(publicKey)
	if err != nil {
		return err
	}
	signature, err := publisher.SignSoftwarePublisher(keyID, *version, *downloadURL,
		artifact.SHA256, artifact.Size)
	if err != nil {
		return err
	}
	sidecar := *out
	if strings.TrimSpace(sidecar) == "" {
		sidecar = software.PublisherPath(dir, name)
	}
	if err := software.SavePublisherSignature(sidecar, software.PublisherSignature{
		KeyID:     keyID,
		Signature: signature,
	}); err != nil {
		return err
	}

	fmt.Printf("publisher public key: %s\n", publicKey)
	fmt.Printf("publisher key id: %s\n", keyID)
	fmt.Printf("release: %s %s %d\n", name, artifact.SHA256, artifact.Size)
	fmt.Printf("sidecar: %s\n", sidecar)
	fmt.Printf("chast-server: --software-publisher-key %s\n", publicKey)
	fmt.Printf("host/viewer: --publisher-pubkey %s\n", publicKey)
	return nil
}

func runManifest(args []string) error {
	fs := flag.NewFlagSet("chast-publish manifest", flag.ExitOnError)
	keyPath := fs.String("key", "", "publisher Ed25519 seed file (base64, 32 bytes)")
	releasePath := fs.String("file", "", "release executable to describe")
	version := fs.String("version", "", "release version")
	releaseName := fs.String("name", "", "release file name (default: base name of --file)")
	buildID := fs.String("build-id", "", "build identifier (default: version and digest prefix)")
	manifestPath := fs.String("out", "", "manifest path (default: <file-dir>/"+release.ManifestName+")")
	signaturePath := fs.String("sig-out", "", "signature path (default: <manifest>.sig)")
	create := fs.Bool("create", false, "create the key file when it does not exist")
	fs.Parse(args)

	if strings.TrimSpace(*keyPath) == "" {
		return fmt.Errorf("--key is required")
	}
	if strings.TrimSpace(*releasePath) == "" {
		return fmt.Errorf("--file is required")
	}
	if strings.TrimSpace(*version) == "" {
		return fmt.Errorf("--version is required")
	}
	if _, err := os.Stat(*keyPath); err != nil {
		if !os.IsNotExist(err) {
			return fmt.Errorf("publisher key %s: %w", *keyPath, err)
		}
		if !*create {
			return fmt.Errorf("publisher key %s does not exist; pass --create to generate it", *keyPath)
		}
	}

	file := filepath.Clean(*releasePath)
	dir := filepath.Dir(file)
	defaultName := filepath.Base(file)
	name := strings.TrimSpace(*releaseName)
	if name == "" {
		name = defaultName
	}
	artifact, err := software.Load(dir, defaultName)
	if err != nil {
		return err
	}
	if artifact.Name != name {
		return fmt.Errorf("--name must match the release file name %q", artifact.Name)
	}

	publisher, err := identity.LoadOrCreateServer(*keyPath)
	if err != nil {
		return fmt.Errorf("publisher key %s: %w", *keyPath, err)
	}
	publicKey := publisher.PublicKeyText()
	keyID, err := identity.PublisherKeyID(publicKey)
	if err != nil {
		return err
	}
	build := strings.TrimSpace(*buildID)
	if build == "" {
		build = strings.TrimSpace(*version) + "-" + artifact.SHA256[:12]
	}
	manifestBytes, err := release.Encode(release.Manifest{
		KeyID:   keyID,
		Name:    name,
		Version: strings.TrimSpace(*version),
		Size:    artifact.Size,
		SHA256:  artifact.SHA256,
		BuildID: build,
	})
	if err != nil {
		return err
	}
	signature, err := publisher.SignReleaseManifest(manifestBytes)
	if err != nil {
		return err
	}

	manifestOutput := strings.TrimSpace(*manifestPath)
	if manifestOutput == "" {
		manifestOutput = filepath.Join(dir, release.ManifestName)
	}
	signatureOutput := strings.TrimSpace(*signaturePath)
	if signatureOutput == "" {
		signatureOutput = manifestOutput + ".sig"
	}
	if err := writeFileAtomic(manifestOutput, manifestBytes, 0o644); err != nil {
		return fmt.Errorf("write release manifest: %w", err)
	}
	if err := writeFileAtomic(signatureOutput, []byte(signature+"\n"), 0o644); err != nil {
		return fmt.Errorf("write release signature: %w", err)
	}

	fmt.Printf("publisher public key: %s\n", publicKey)
	fmt.Printf("publisher key id: %s\n", keyID)
	fmt.Printf("release: %s %s %d\n", name, artifact.SHA256, artifact.Size)
	fmt.Printf("manifest: %s\n", manifestOutput)
	fmt.Printf("signature: %s\n", signatureOutput)
	if name == "chast-host.exe" {
		fmt.Printf("configure host with:\n")
		fmt.Printf("  -DCHAST_PORTABLE_HELPER_RELEASE_PUBKEY=%s\n", publicKey)
		fmt.Printf("  -DCHAST_PORTABLE_HELPER_RELEASE_KEY_ID=%s\n", keyID)
		fmt.Printf("  -DCHAST_PORTABLE_HELPER_RELEASE_KEYS=%s:%s\n", keyID, publicKey)
		fmt.Printf("  -DCHAST_PORTABLE_HELPER_RELEASE_NAME=%s\n", name)
	}
	return nil
}

func runVerify(args []string) error {
	fs := flag.NewFlagSet("chast-publish verify", flag.ExitOnError)
	releasePath := fs.String("file", "", "release artifact to verify, e.g. chast-0.1.0-setup.exe")
	manifestPath := fs.String("manifest", "", "manifest path (default: <file>.release-manifest)")
	signaturePath := fs.String("sig", "", "detached signature path (default: <manifest>.sig)")
	var publisherKeys []string
	fs.Func("publisher-key", "pinned release publisher Ed25519 public key; repeat during key rotation", func(value string) error {
		for _, part := range strings.Split(value, ",") {
			if part = strings.TrimSpace(part); part != "" {
				publisherKeys = append(publisherKeys, part)
			}
		}
		return nil
	})
	fs.Parse(args)

	if strings.TrimSpace(*releasePath) == "" {
		return errors.New("--file is required")
	}
	file, err := filepath.Abs(*releasePath)
	if err != nil {
		return err
	}
	manifest := strings.TrimSpace(*manifestPath)
	if manifest == "" {
		manifest = file + release.InstallerManifestSuffix
	}
	signature := strings.TrimSpace(*signaturePath)
	if signature == "" {
		signature = manifest + ".sig"
	}
	keys, err := identity.ParsePublisherKeys(publisherKeys)
	if err != nil {
		return fmt.Errorf("--publisher-key: %w", err)
	}
	if len(keys) == 0 {
		return errors.New("--publisher-key is required; obtain it from the published release record, not from the same download directory")
	}
	encoded, err := release.ReadManifest(manifest)
	if err != nil {
		return fmt.Errorf("read manifest: %w", err)
	}
	signatureText, err := release.ReadSignature(signature)
	if err != nil {
		return fmt.Errorf("read signature: %w", err)
	}
	verified, err := release.VerifyArtifactFile(file, encoded, signatureText, keys)
	if err != nil {
		return err
	}
	fmt.Printf("release manifest verified\n")
	fmt.Printf("name: %s\n", verified.Name)
	fmt.Printf("version: %s\n", verified.Version)
	fmt.Printf("size: %d\n", verified.Size)
	fmt.Printf("sha256: %s\n", verified.SHA256)
	fmt.Printf("build id: %s\n", verified.BuildID)
	fmt.Printf("publisher key id: %s\n", verified.KeyID)
	return nil
}

func runRecord(args []string) error {
	fs := flag.NewFlagSet("chast-publish record", flag.ExitOnError)
	keyPath := fs.String("key", "", "publisher Ed25519 seed file")
	version := fs.String("version", "", "release version")
	buildID := fs.String("build-id", "", "build identifier (default: the host manifest's build id, or version plus digest prefix)")
	output := fs.String("out", "", "record path (default: <first artifact>.release-record.json)")
	var artifacts []string
	fs.Func("artifact", "signed artifact to list; repeat for each distributed file", func(value string) error {
		if value = strings.TrimSpace(value); value != "" {
			artifacts = append(artifacts, value)
		}
		return nil
	})
	fs.Parse(args)

	if strings.TrimSpace(*keyPath) == "" {
		return errors.New("--key is required")
	}
	if strings.TrimSpace(*version) == "" {
		return errors.New("--version is required")
	}
	if len(artifacts) == 0 {
		return errors.New("--artifact is required")
	}
	if _, err := os.Stat(*keyPath); err != nil {
		if os.IsNotExist(err) {
			return fmt.Errorf("publisher key %s does not exist", *keyPath)
		}
		return fmt.Errorf("publisher key %s: %w", *keyPath, err)
	}
	publisher, err := identity.LoadOrCreateServer(*keyPath)
	if err != nil {
		return fmt.Errorf("publisher key %s: %w", *keyPath, err)
	}
	entries := make([]release.RecordArtifact, 0, len(artifacts))
	build := strings.TrimSpace(*buildID)
	for _, value := range artifacts {
		file, err := filepath.Abs(value)
		if err != nil {
			return err
		}
		manifest, err := artifactManifestPath(file)
		if err != nil {
			return err
		}
		entry, err := release.RecordArtifactFor(file, manifest, publisher)
		if err != nil {
			return fmt.Errorf("%s: %w", filepath.Base(file), err)
		}
		if build == "" {
			encoded, err := release.ReadManifest(manifest)
			if err != nil {
				return err
			}
			parsed, err := release.Parse(encoded)
			if err != nil {
				return err
			}
			build = parsed.BuildID
		}
		entries = append(entries, entry)
	}
	if build == "" {
		return errors.New("--build-id is required when no host manifest supplies one")
	}
	encoded, err := release.BuildRecord(strings.TrimSpace(*version), build, publisher, entries)
	if err != nil {
		return err
	}
	signature, err := release.SignRecord(publisher, encoded)
	if err != nil {
		return err
	}
	recordPath := strings.TrimSpace(*output)
	if recordPath == "" {
		first, err := filepath.Abs(artifacts[0])
		if err != nil {
			return err
		}
		recordPath = first + ".release-record.json"
	}
	if err := release.WriteRecord(recordPath, encoded, signature); err != nil {
		return err
	}
	fmt.Printf("release record: %s\n", recordPath)
	fmt.Printf("signature: %s.sig\n", recordPath)
	fmt.Printf("version: %s\n", *version)
	fmt.Printf("build id: %s\n", build)
	fmt.Printf("artifacts: %d\n", len(entries))
	return nil
}

func artifactManifestPath(file string) (string, error) {
	if strings.EqualFold(filepath.Base(file), "chast-host.exe") {
		return filepath.Join(filepath.Dir(file), release.ManifestName), nil
	}
	candidate := file + release.InstallerManifestSuffix
	if _, err := os.Stat(candidate); err == nil {
		return candidate, nil
	}
	if _, err := os.Stat(filepath.Join(filepath.Dir(file), release.ManifestName)); err == nil {
		return filepath.Join(filepath.Dir(file), release.ManifestName), nil
	}
	return "", fmt.Errorf("no signed manifest found for %s", filepath.Base(file))
}

func runVerifyRecord(args []string) error {
	fs := flag.NewFlagSet("chast-publish verify-record", flag.ExitOnError)
	recordPath := fs.String("record", "", "signed release record")
	signaturePath := fs.String("sig", "", "record signature path (default: <record>.sig)")
	var publisherKeys []string
	fs.Func("publisher-key", "pinned release publisher Ed25519 public key; repeat during key rotation", func(value string) error {
		for _, part := range strings.Split(value, ",") {
			if part = strings.TrimSpace(part); part != "" {
				publisherKeys = append(publisherKeys, part)
			}
		}
		return nil
	})
	fs.Parse(args)

	if strings.TrimSpace(*recordPath) == "" {
		return errors.New("--record is required")
	}
	path, err := filepath.Abs(*recordPath)
	if err != nil {
		return err
	}
	signatureFile := strings.TrimSpace(*signaturePath)
	if signatureFile == "" {
		signatureFile = path + ".sig"
	}
	keys, err := identity.ParsePublisherKeys(publisherKeys)
	if err != nil {
		return fmt.Errorf("--publisher-key: %w", err)
	}
	encoded, err := release.ReadRecord(path)
	if err != nil {
		return fmt.Errorf("read record: %w", err)
	}
	signature, err := release.ReadSignature(signatureFile)
	if err != nil {
		return fmt.Errorf("read record signature: %w", err)
	}
	record, err := release.VerifyRecord(path, encoded, signature, keys)
	if err != nil {
		return err
	}
	fmt.Printf("release record verified\n")
	fmt.Printf("version: %s\n", record.Version)
	fmt.Printf("build id: %s\n", record.BuildID)
	fmt.Printf("publisher key id: %s\n", record.PublisherKeyID)
	for _, artifact := range record.Artifacts {
		fmt.Printf("artifact: %s %d %s\n", artifact.Name, artifact.Size, artifact.SHA256)
	}
	return nil
}

// runVerifySidecar checks a hosted release's .pubsig against the bytes on
// disk, so the packaging step proves what chast-server will accept at startup.
func runVerifySidecar(args []string) error {
	fs := flag.NewFlagSet("chast-publish verify-sidecar", flag.ExitOnError)
	releasePath := fs.String("file", "", "hosted release artifact")
	version := fs.String("version", "", "release version advertised by chast-server")
	downloadURL := fs.String("url", "", "absolute http(s) download URL of the release")
	sidecarPath := fs.String("sidecar", "", "sidecar path (default: <file>.pubsig)")
	var publisherKeys []string
	fs.Func("publisher-key", "pinned release publisher Ed25519 public key; repeat during key rotation", func(value string) error {
		for _, part := range strings.Split(value, ",") {
			if part = strings.TrimSpace(part); part != "" {
				publisherKeys = append(publisherKeys, part)
			}
		}
		return nil
	})
	fs.Parse(args)

	if strings.TrimSpace(*releasePath) == "" {
		return errors.New("--file is required")
	}
	if strings.TrimSpace(*version) == "" {
		return errors.New("--version is required")
	}
	if strings.TrimSpace(*downloadURL) == "" {
		return errors.New("--url is required")
	}
	keys, err := identity.ParsePublisherKeys(publisherKeys)
	if err != nil {
		return fmt.Errorf("--publisher-key: %w", err)
	}
	if len(keys) == 0 {
		return errors.New("--publisher-key is required")
	}
	file := filepath.Clean(*releasePath)
	artifact, err := software.Load(filepath.Dir(file), filepath.Base(file))
	if err != nil {
		return err
	}
	sidecar := strings.TrimSpace(*sidecarPath)
	if sidecar == "" {
		sidecar = software.PublisherPath(filepath.Dir(file), artifact.Name)
	}
	raw, err := os.ReadFile(sidecar)
	if err != nil {
		return fmt.Errorf("read sidecar: %w", err)
	}
	var signature software.PublisherSignature
	if err := json.Unmarshal(raw, &signature); err != nil {
		return fmt.Errorf("read sidecar: %w", err)
	}
	signature.KeyID = strings.TrimSpace(signature.KeyID)
	signature.Signature = strings.TrimSpace(signature.Signature)
	notice := updater.Notice{
		Version:            strings.TrimSpace(*version),
		URL:                strings.TrimSpace(*downloadURL),
		SHA256:             artifact.SHA256,
		Size:               artifact.Size,
		PublisherKeyID:     signature.KeyID,
		PublisherSignature: signature.Signature,
	}
	if err := updater.VerifyPublisher(notice, publisherKeys...); err != nil {
		return err
	}
	fmt.Printf("update notice sidecar verified\n")
	fmt.Printf("release: %s %s %d\n", artifact.Name, artifact.SHA256, artifact.Size)
	fmt.Printf("publisher key id: %s\n", signature.KeyID)
	return nil
}

func writeFileAtomic(path string, data []byte, mode os.FileMode) error {
	dir := filepath.Dir(path)
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return err
	}
	temp, err := os.CreateTemp(dir, ".chast-release-*")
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
		return err
	}
	removeTemp = false
	return nil
}
