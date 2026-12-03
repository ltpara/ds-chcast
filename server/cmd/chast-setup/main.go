// Command chast-setup installs and removes chast on Windows. The release zip
// is either a separate file (--payload) or appended to this executable by
// cmd/chast-package.
package main

import (
	"errors"
	"flag"
	"fmt"
	"os"
	"path/filepath"
	"strings"

	"github.com/ltpara/ds-chcast/server/internal/identity"
	"github.com/ltpara/ds-chcast/server/internal/release"
	"github.com/ltpara/ds-chcast/server/internal/setup"
)

var (
	version = "dev"
	// publisherKeySet is injected with -ldflags for release builds. It is a
	// comma-separated rotation set of Ed25519 public keys.
	publisherKeySet = ""
	// allowUnsignedInstaller is injected only for local development builds.
	// A shipped installer must never set it.
	allowUnsignedInstaller = ""
)

func main() {
	if err := run(); err != nil {
		fmt.Fprintln(os.Stderr, "chast-setup:", err)
		os.Exit(1)
	}
}

func run() error {
	var (
		payloadPath    = flag.String("payload", "", "release zip to install; empty uses the payload appended to this executable")
		root           = flag.String("root", "", "install directory; defaults per-user or, with --machine, under Program Files")
		appID          = flag.String("app-id", "chast", "name of the Programs and Features entry")
		appVersion     = flag.String("version", version, "version recorded in Programs and Features")
		machine        = flag.Bool("machine", false, "install for all users under Program Files (requires elevation)")
		service        = flag.Bool("service", false, "register chast-host as a Windows service (requires --machine)")
		shortcut       = flag.Bool("shortcut", true, "create a Start Menu shortcut")
		register       = flag.Bool("register", true, "write the Programs and Features entry")
		protocol       = flag.Bool("protocol", true, "register the chast:// URL scheme")
		uninstall      = flag.Bool("uninstall", false, "remove the installed files and registration")
		list           = flag.Bool("list", false, "list the payload entries and exit")
		quiet          = flag.Bool("quiet", false, "suppress progress output")
		allowDowngrade = flag.Bool("allow-downgrade", false,
			"allow replacing a newer installed version; review rollback first")
		vdisplay      = flag.Bool("virtual-display", false, "install the bundled usbmmidd driver (requires --machine)")
		vdisplayN     = flag.Int("virtual-display-count", 1, "virtual monitors to enable during install (1-4)")
		verify        = flag.Bool("verify-release", false, "verify this installer against its signed manifest and exit")
		manifest      = flag.String("manifest", "", "release manifest path (default: <installer>.release-manifest)")
		signature     = flag.String("signature", "", "detached signature path (default: <manifest>.sig)")
		allowUnsigned = flag.Bool("allow-unsigned-install", false,
			"allow an unsigned development installer; rejected unless the build explicitly enables it")
	)
	var publisherKeys []string
	flag.Func("publisher-key", "pinned release publisher Ed25519 public key; repeat during key rotation", func(value string) error {
		for _, part := range strings.Split(value, ",") {
			if part = strings.TrimSpace(part); part != "" {
				publisherKeys = append(publisherKeys, part)
			}
		}
		return nil
	})
	flag.Parse()

	if *verify {
		return verifyInstaller(*manifest, *signature, publisherKeys)
	}
	if *allowUnsigned && !unsignedInstallerAllowed() {
		return errors.New("this build does not permit unsigned installs; use a signed release or a development build made with -AllowUnsignedInstaller")
	}

	install := setup.Options{
		Root:                *root,
		AppID:               *appID,
		Version:             *appVersion,
		Machine:             *machine,
		Service:             *service,
		Shortcut:            *shortcut,
		Register:            *register,
		Protocol:            *protocol,
		VirtualDisplay:      *vdisplay,
		VirtualDisplayCount: *vdisplayN,
		Quiet:               *quiet,
		AllowDowngrade:      *allowDowngrade,
	}
	install.Logf = func(format string, args ...any) {
		if !*quiet {
			fmt.Printf("chast-setup: "+format+"\n", args...)
		}
	}
	if install.Root == "" {
		root, err := setup.DefaultRoot(*machine)
		if err != nil {
			return err
		}
		install.Root = root
	}
	if *service && !*machine {
		return fmt.Errorf("--service requires --machine")
	}
	if *vdisplay && !*machine {
		return fmt.Errorf("--virtual-display requires --machine")
	}
	if *vdisplay && (*vdisplayN < 1 || *vdisplayN > 4) {
		return fmt.Errorf("--virtual-display-count must be from 1 to 4")
	}

	if *uninstall {
		if *machine && !setup.IsElevated() {
			return fmt.Errorf("--uninstall --machine requires an elevated prompt")
		}
		if err := setup.Uninstall(install); err != nil {
			return err
		}
		return nil
	}

	source := *payloadPath
	var selfFile *os.File
	if source == "" {
		self, err := os.Executable()
		if err != nil {
			return fmt.Errorf("locate the installer: %w", err)
		}
		selfFile, err = os.Open(self)
		if err != nil {
			return fmt.Errorf("open the installer: %w", err)
		}
		defer selfFile.Close()
		if !*list {
			keys, err := buildPublisherKeys()
			if err != nil {
				return err
			}
			verified, err := verifyInstallerForInstall(selfFile, self, keys, *allowUnsigned)
			if err != nil {
				return err
			}
			if verified.Name != "" {
				install.Logf("verified %s %s with publisher key %s",
					verified.Name, verified.Version, verified.KeyID)
			}
		}
		install.SourceFile = selfFile
		source = self
	} else if !*list {
		if !*allowUnsigned {
			return errors.New("--payload is only available in an unsigned development build; use the packaged single-file installer")
		}
		keys, err := buildPublisherKeys()
		if err != nil {
			return err
		}
		if len(keys) != 0 {
			return errors.New("a signed installer build cannot use --payload")
		}
	}
	var payload *setup.Payload
	var err error
	if selfFile != nil {
		payload, err = setup.OpenPayloadFile(selfFile)
	} else {
		payload, err = setup.OpenPayload(source)
	}
	if err != nil {
		return err
	}
	defer payload.Close()
	if *list {
		fmt.Printf("%d files, %d bytes\n", payload.Files, payload.Bytes)
		for _, name := range payload.Entries() {
			fmt.Println(name)
		}
		return nil
	}
	if *machine && !setup.IsElevated() {
		return fmt.Errorf("--machine requires an elevated prompt")
	}
	if err := setup.Install(payload, install); err != nil {
		return err
	}
	return nil
}

// verifyInstaller proves that the running executable is the release named by
// its signed manifest. The publisher key must come from an independent
// channel; a key downloaded beside the installer establishes no identity.
func verifyInstaller(manifestPath, signaturePath string, publisherKeys []string) error {
	executable, err := os.Executable()
	if err != nil {
		return fmt.Errorf("locate the installer: %w", err)
	}
	return verifyInstallerAt(executable, manifestPath, signaturePath, publisherKeys)
}

func verifyInstallerAt(executable, manifestPath, signaturePath string, publisherKeys []string) error {
	if strings.TrimSpace(manifestPath) == "" {
		manifestPath = executable + release.InstallerManifestSuffix
	}
	if strings.TrimSpace(signaturePath) == "" {
		signaturePath = filepath.Clean(manifestPath) + ".sig"
	}
	keys, err := identity.ParsePublisherKeys(publisherKeys)
	if err != nil {
		return fmt.Errorf("--publisher-key: %w", err)
	}
	if len(keys) == 0 {
		return fmt.Errorf("--verify-release needs --publisher-key from the published release record")
	}
	file, err := os.Open(executable)
	if err != nil {
		return fmt.Errorf("locate the installer: %w", err)
	}
	defer file.Close()
	verified, err := checkInstallerAt(file, executable, manifestPath, signaturePath, keys)
	if err != nil {
		return err
	}
	fmt.Printf("installer verified: %s %s %d bytes\n", verified.Name,
		verified.Version, verified.Size)
	fmt.Printf("sha256: %s\n", verified.SHA256)
	fmt.Printf("publisher key id: %s\n", verified.KeyID)
	return nil
}

func checkInstallerAt(file *os.File, executable, manifestPath, signaturePath string,
	keys []identity.PublisherKey) (release.Manifest, error) {
	encoded, err := release.ReadManifest(manifestPath)
	if err != nil {
		return release.Manifest{}, fmt.Errorf("read manifest: %w", err)
	}
	signatureText, err := release.ReadSignature(signaturePath)
	if err != nil {
		return release.Manifest{}, fmt.Errorf("read signature: %w", err)
	}
	return release.VerifyArtifact(file, executable, encoded, signatureText, keys)
}

func buildPublisherKeys() ([]identity.PublisherKey, error) {
	values := make([]string, 0, 8)
	for _, value := range strings.Split(publisherKeySet, ",") {
		if value = strings.TrimSpace(value); value != "" {
			values = append(values, value)
		}
	}
	keys, err := identity.ParsePublisherKeys(values)
	if err != nil {
		return nil, fmt.Errorf("compiled publisher key set: %w", err)
	}
	return keys, nil
}

func unsignedInstallerAllowed() bool {
	return allowUnsignedInstaller == "1"
}

// verifyInstallerForInstall checks the running installer before its appended
// payload is opened. A release build pins the publisher keys at compile time;
// only an explicitly marked development build may skip this check.
func verifyInstallerForInstall(file *os.File, executable string, keys []identity.PublisherKey,
	allowUnsigned bool) (release.Manifest, error) {
	if len(keys) == 0 {
		if allowUnsigned && unsignedInstallerAllowed() {
			return release.Manifest{}, nil
		}
		return release.Manifest{}, errors.New("this installer has no pinned release publisher key; obtain a signed release")
	}
	if allowUnsigned {
		return release.Manifest{}, errors.New("a signed installer build cannot skip release verification")
	}
	manifestPath := executable + release.InstallerManifestSuffix
	signaturePath := manifestPath + ".sig"
	verified, err := checkInstallerAt(file, executable, manifestPath, signaturePath, keys)
	if err != nil {
		return release.Manifest{}, fmt.Errorf("verify the installer before installation: %w", err)
	}
	return verified, nil
}
