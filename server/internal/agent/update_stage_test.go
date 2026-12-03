package agent

import (
	"context"
	"encoding/json"
	"errors"
	"io"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"github.com/ltpara/ds-chcast/server/internal/identity"
	"github.com/ltpara/ds-chcast/server/internal/release"
	"github.com/ltpara/ds-chcast/server/internal/software"
	"github.com/ltpara/ds-chcast/server/internal/updater"
)

func signedInstallerFixture(t *testing.T, name string,
	body []byte) ([]byte, []byte, *identity.Server) {
	t.Helper()
	publisher, err := identity.GenerateServer()
	if err != nil {
		t.Fatal(err)
	}
	keyID, err := identity.PublisherKeyID(publisher.PublicKeyText())
	if err != nil {
		t.Fatal(err)
	}
	manifest, err := release.Encode(release.Manifest{
		KeyID:   keyID,
		Name:    name,
		Version: "3.0.0",
		Size:    int64(len(body)),
		SHA256:  release.Digest(body),
		BuildID: "agent-test",
	})
	if err != nil {
		t.Fatal(err)
	}
	signature, err := publisher.SignReleaseManifest(manifest)
	if err != nil {
		t.Fatal(err)
	}
	return manifest, []byte(signature + "\n"), publisher
}

func installerServer(t *testing.T, name string, body, manifest, signature []byte,
	omitSignature bool) *httptest.Server {
	t.Helper()
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		switch r.URL.Path {
		case "/software/" + name:
			_, _ = w.Write(body)
		case "/software/" + name + release.InstallerManifestSuffix:
			_, _ = w.Write(manifest)
		case "/software/" + name + release.InstallerSignatureSuffix:
			if omitSignature {
				http.NotFound(w, r)
				return
			}
			_, _ = w.Write(signature)
		default:
			http.NotFound(w, r)
		}
	}))
	t.Cleanup(srv.Close)
	return srv
}

func updateNotice(t *testing.T, srv *httptest.Server, name string, body []byte) updater.Notice {
	t.Helper()
	return updater.Notice{
		Version: "3.0.0",
		URL:     srv.URL + "/software/" + name,
		SHA256:  release.Digest(body),
		Size:    int64(len(body)),
	}
}

func TestStageVerifiedInstallerRequiresSignedSidecars(t *testing.T) {
	name := "chast-3.0.0-setup.exe"
	body := []byte("installer with an appended payload")
	manifest, signature, publisher := signedInstallerFixture(t, name, body)
	publicKey := publisher.PublicKeyText()
	srv := installerServer(t, name, body, manifest, signature, false)
	notice := updateNotice(t, srv, name, body)

	dir := t.TempDir()
	path, err := stageVerifiedInstaller(context.Background(), srv.Client(), notice, dir,
		[]string{publicKey})
	if err != nil {
		t.Fatalf("stageVerifiedInstaller: %v", err)
	}
	if filepath.Base(path) != name {
		t.Fatalf("staged %q, want %q", path, name)
	}
	raw, err := os.ReadFile(path)
	if err != nil || string(raw) != string(body) {
		t.Fatalf("staged installer = %q, %v", raw, err)
	}
	for _, suffix := range []string{
		release.InstallerManifestSuffix,
		release.InstallerSignatureSuffix,
	} {
		if _, err := os.Stat(path + suffix); err != nil {
			t.Fatalf("staged sidecar %s: %v", suffix, err)
		}
	}

	other, err := identity.GenerateServer()
	if err != nil {
		t.Fatal(err)
	}
	if _, err := stageVerifiedInstaller(context.Background(), srv.Client(), notice,
		t.TempDir(), []string{other.PublicKeyText()}); err == nil ||
		!strings.Contains(err.Error(), "installer signature") {
		t.Fatalf("wrong publisher key = %v", err)
	}
}

func TestStageVerifiedInstallerNeverStagesWithoutSidecars(t *testing.T) {
	name := "chast-3.0.0-setup.exe"
	body := []byte("installer with an appended payload")
	manifest, signature, publisher := signedInstallerFixture(t, name, body)
	publicKey := publisher.PublicKeyText()
	srv := installerServer(t, name, body, manifest, signature, true)
	notice := updateNotice(t, srv, name, body)

	// The installer refuses to run without its signed sidecars, so the agent
	// must not hand it to the launcher even when it has no key of its own.
	for _, keys := range [][]string{nil, {publicKey}} {
		if _, err := stageVerifiedInstaller(context.Background(), srv.Client(), notice,
			t.TempDir(), keys); err == nil ||
			!strings.Contains(err.Error(), "release metadata") {
			t.Fatalf("missing sidecar with keys %v = %v", keys, err)
		}
	}
}

func TestRunUpdateLaunchesOnlyAfterSignedSidecars(t *testing.T) {
	name := "chast-3.0.0-setup.exe"
	body := []byte("installer with an appended payload")
	manifest, signature, publisher := signedInstallerFixture(t, name, body)
	publicKey := publisher.PublicKeyText()
	srv := installerServer(t, name, body, manifest, signature, false)

	server, err := identity.GenerateServer()
	if err != nil {
		t.Fatal(err)
	}
	parsed, err := identity.ParsePublisherKeys([]string{publicKey})
	if err != nil || len(parsed) != 1 {
		t.Fatalf("parse publisher key: %v", err)
	}
	noticeFor := func() updater.Notice {
		n := updateNotice(t, srv, name, body)
		n.Signature, err = server.SignSoftware(n.Version, n.URL, n.SHA256, n.Size)
		if err != nil {
			t.Fatal(err)
		}
		n.PublisherKeyID, err = identity.PublisherKeyID(publicKey)
		if err != nil {
			t.Fatal(err)
		}
		n.PublisherSignature, err = publisher.SignSoftwarePublisher(n.PublisherKeyID,
			n.Version, n.URL, n.SHA256, n.Size)
		if err != nil {
			t.Fatal(err)
		}
		return n
	}
	host := func(t *testing.T, updateDir string) (*HostAgent, *int) {
		h, _ := testHostAgent(t)
		h.ctx = context.Background()
		h.cfg.ServerPublicKey = server.PublicKeyText()
		h.cfg.PublisherPublicKeys = []string{publicKey}
		h.cfg.UpdateDir = updateDir
		launches := 0
		h.launchUpdate = func(string) error {
			launches++
			return nil
		}
		return h, &launches
	}

	t.Run("signed release launches once", func(t *testing.T) {
		h, launches := host(t, t.TempDir())
		h.runUpdate(noticeFor())
		if *launches != 1 {
			t.Fatalf("launch count = %d, want 1", *launches)
		}
	})

	t.Run("download failure is classified", func(t *testing.T) {
		n := noticeFor()
		n.URL = srv.URL + "/software/absent.exe"
		n.SHA256 = release.Digest(body)
		if _, err := stageVerifiedInstaller(context.Background(), srv.Client(), n,
			t.TempDir(), []string{publicKey}); !errors.Is(err, errUpdateDownload) {
			t.Fatalf("download error = %v, want errUpdateDownload", err)
		}
	})

	t.Run("download digest mismatch is classified", func(t *testing.T) {
		n := noticeFor()
		n.SHA256 = strings.Repeat("0", 64)
		if _, err := stageVerifiedInstaller(context.Background(), srv.Client(), n,
			t.TempDir(), []string{publicKey}); !errors.Is(err, errUpdateDownload) {
			t.Fatalf("digest error = %v, want errUpdateDownload", err)
		}
	})

	t.Run("missing sidecar never launches", func(t *testing.T) {
		missing := installerServer(t, name, body, manifest, signature, true)
		n := updateNotice(t, missing, name, body)
		n.Signature, err = server.SignSoftware(n.Version, n.URL, n.SHA256, n.Size)
		if err != nil {
			t.Fatal(err)
		}
		n.PublisherKeyID, err = identity.PublisherKeyID(publicKey)
		if err != nil {
			t.Fatal(err)
		}
		n.PublisherSignature, err = publisher.SignSoftwarePublisher(n.PublisherKeyID,
			n.Version, n.URL, n.SHA256, n.Size)
		if err != nil {
			t.Fatal(err)
		}
		h, launches := host(t, t.TempDir())
		h.runUpdate(n)
		if *launches != 0 {
			t.Fatalf("launch count = %d, want 0", *launches)
		}
	})

	t.Run("wrong publisher key never launches", func(t *testing.T) {
		other, err := identity.GenerateServer()
		if err != nil {
			t.Fatal(err)
		}
		h, launches := host(t, t.TempDir())
		h.cfg.PublisherPublicKeys = []string{other.PublicKeyText()}
		h.runUpdate(noticeFor())
		if *launches != 0 {
			t.Fatalf("launch count = %d, want 0", *launches)
		}
	})

	t.Run("tampered notice never launches", func(t *testing.T) {
		h, launches := host(t, t.TempDir())
		n := noticeFor()
		n.Version = "9.9.9"
		h.runUpdate(n)
		if *launches != 0 {
			t.Fatalf("launch count = %d, want 0", *launches)
		}
	})
}

func TestHostedUpdateLocalHTTPEndToEnd(t *testing.T) {
	name := "chast-3.1.0-setup.exe"
	version := "3.1.0"
	softwareDir := t.TempDir()
	realInstallerPath := strings.TrimSpace(os.Getenv("CHAST_E2E_INSTALLER_PATH"))
	publisherSeedPath := strings.TrimSpace(os.Getenv("CHAST_E2E_PUBLISHER_SEED"))
	serverBaseURL := strings.TrimRight(strings.TrimSpace(os.Getenv("CHAST_E2E_SERVER_URL")), "/")
	if (realInstallerPath == "") != (publisherSeedPath == "") ||
		(serverBaseURL != "" && realInstallerPath == "") {
		t.Fatal("CHAST_E2E_SERVER_URL requires CHAST_E2E_INSTALLER_PATH and CHAST_E2E_PUBLISHER_SEED")
	}
	installerPath := filepath.Join(softwareDir, name)
	var publisher *identity.Server
	var manifest []byte
	var manifestSignature string
	var err error
	if realInstallerPath == "" {
		installer := []byte("local hosted signed installer fixture")
		if err := os.WriteFile(installerPath, installer, 0o600); err != nil {
			t.Fatal(err)
		}
		publisher, err = identity.GenerateServer()
		if err != nil {
			t.Fatal(err)
		}
	} else {
		name = filepath.Base(realInstallerPath)
		if !software.ValidName(name) {
			t.Fatalf("real installer has invalid hosted file name %q", name)
		}
		installerPath = filepath.Join(softwareDir, name)
		copyFixtureFile(t, realInstallerPath, installerPath)
		copyFixtureFile(t, realInstallerPath+release.InstallerManifestSuffix,
			installerPath+release.InstallerManifestSuffix)
		copyFixtureFile(t, realInstallerPath+release.InstallerSignatureSuffix,
			installerPath+release.InstallerSignatureSuffix)
		if _, err := os.Stat(realInstallerPath + software.PublisherSuffix); err == nil {
			copyFixtureFile(t, realInstallerPath+software.PublisherSuffix,
				installerPath+software.PublisherSuffix)
		} else if serverBaseURL != "" {
			t.Fatalf("read hosted .pubsig: %v", err)
		}
		publisher, err = identity.LoadOrCreateServer(publisherSeedPath)
		if err != nil {
			t.Fatalf("load test publisher seed: %v", err)
		}
		manifest, err = release.ReadManifest(installerPath + release.InstallerManifestSuffix)
		if err != nil {
			t.Fatal(err)
		}
		parsedManifest, err := release.Parse(manifest)
		if err != nil {
			t.Fatal(err)
		}
		version = parsedManifest.Version
		keyID, err := identity.PublisherKeyID(publisher.PublicKeyText())
		if err != nil {
			t.Fatal(err)
		}
		if !strings.EqualFold(keyID, parsedManifest.KeyID) {
			t.Fatalf("test seed key id %q does not match installer manifest %q", keyID, parsedManifest.KeyID)
		}
		manifestSignature, err = release.ReadSignature(installerPath + release.InstallerSignatureSuffix)
		if err != nil {
			t.Fatal(err)
		}
		keys, err := identity.ParsePublisherKeys([]string{publisher.PublicKeyText()})
		if err != nil {
			t.Fatal(err)
		}
		if _, err := release.VerifyArtifactFile(installerPath, manifest, manifestSignature, keys); err != nil {
			t.Fatalf("verify real installer before hosting: %v", err)
		}
	}

	var srv *httptest.Server
	downloadURL := ""
	if serverBaseURL != "" {
		downloadURL = serverBaseURL + software.RoutePrefix + name
	} else {
		mux := http.NewServeMux()
		handler := software.Handler(softwareDir)
		mux.Handle("GET /software/{name}", handler)
		mux.Handle("HEAD /software/{name}", handler)
		srv = httptest.NewServer(mux)
		t.Cleanup(srv.Close)
		downloadURL = srv.URL + software.RoutePrefix + name
	}

	serverPublicKey := ""
	var serverIdentity *identity.Server
	if serverBaseURL == "" {
		serverIdentity, err = identity.GenerateServer()
		if err != nil {
			t.Fatal(err)
		}
		serverPublicKey = serverIdentity.PublicKeyText()
	}
	artifact, err := software.Load(softwareDir, name)
	if err != nil {
		t.Fatal(err)
	}
	keyID, err := identity.PublisherKeyID(publisher.PublicKeyText())
	if err != nil {
		t.Fatal(err)
	}
	if manifest == nil {
		manifest, err = release.Encode(release.Manifest{
			KeyID:   keyID,
			Name:    name,
			Version: version,
			Size:    artifact.Size,
			SHA256:  artifact.SHA256,
			BuildID: "local-http-e2e",
		})
		if err != nil {
			t.Fatal(err)
		}
		manifestSignature, err = publisher.SignReleaseManifest(manifest)
		if err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(installerPath+release.InstallerManifestSuffix,
			manifest, 0o600); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(installerPath+release.InstallerSignatureSuffix,
			[]byte(manifestSignature+"\n"), 0o600); err != nil {
			t.Fatal(err)
		}
	}
	var publisherSignature string
	if sidecar, err := software.LoadPublisherSignature(softwareDir, name); err == nil {
		if !strings.EqualFold(sidecar.KeyID, keyID) {
			t.Fatalf(".pubsig key id %q does not match seed key id %q", sidecar.KeyID, keyID)
		}
		publisherSignature = sidecar.Signature
	} else if serverBaseURL != "" {
		t.Fatalf("load URL-bound hosted .pubsig: %v", err)
	} else {
		publisherSignature, err = publisher.SignSoftwarePublisher(keyID, version,
			downloadURL, artifact.SHA256, artifact.Size)
		if err != nil {
			t.Fatal(err)
		}
		if err := software.SavePublisherSignature(software.PublisherPath(softwareDir, name),
			software.PublisherSignature{KeyID: keyID, Signature: publisherSignature}); err != nil {
			t.Fatal(err)
		}
	}

	var notice updater.Notice
	if serverBaseURL != "" {
		response, err := http.Get(serverBaseURL + "/v1/server")
		if err != nil {
			t.Fatalf("read live server notice: %v", err)
		}
		defer response.Body.Close()
		if response.StatusCode != http.StatusOK {
			t.Fatalf("live server notice returned %s", response.Status)
		}
		var info struct {
			PublicKey string        `json:"public_key"`
			Software  *softwareInfo `json:"software"`
		}
		if err := json.NewDecoder(response.Body).Decode(&info); err != nil {
			t.Fatalf("decode live server notice: %v", err)
		}
		if info.Software == nil {
			t.Fatal("live server did not advertise software")
		}
		if info.Software.Version != version || info.Software.URL != downloadURL ||
			info.Software.SHA256 != artifact.SHA256 || info.Software.Size != artifact.Size ||
			info.Software.PublisherKeyID != keyID || info.Software.PublisherSignature != publisherSignature {
			t.Fatalf("live server software notice does not match the hosted release: %+v", info.Software)
		}
		serverPublicKey = info.PublicKey
		notice = updater.Notice{
			Version:            info.Software.Version,
			URL:                info.Software.URL,
			SHA256:             info.Software.SHA256,
			Size:               info.Software.Size,
			Signature:          info.Software.Signature,
			PublisherKeyID:     info.Software.PublisherKeyID,
			PublisherSignature: info.Software.PublisherSignature,
		}
	} else {
		serverNotice, err := serverIdentity.SignSoftware(version, downloadURL,
			artifact.SHA256, artifact.Size)
		if err != nil {
			t.Fatal(err)
		}
		loadedPublisherSignature, err := software.LoadPublisherSignature(softwareDir, name)
		if err != nil {
			t.Fatal(err)
		}
		notice = updater.Notice{
			Version:            version,
			URL:                downloadURL,
			SHA256:             artifact.SHA256,
			Size:               artifact.Size,
			Signature:          serverNotice,
			PublisherKeyID:     loadedPublisherSignature.KeyID,
			PublisherSignature: loadedPublisherSignature.Signature,
		}
	}
	if err := updater.Verify(notice, serverPublicKey); err != nil {
		t.Fatalf("verify server-signed update notice: %v", err)
	}
	if err := updater.VerifyPublisher(notice, publisher.PublicKeyText()); err != nil {
		t.Fatalf("verify hosted .pubsig notice: %v", err)
	}

	updateDir := t.TempDir()
	host, _ := testHostAgent(t)
	host.ctx = context.Background()
	host.cfg.ServerPublicKey = serverPublicKey
	host.cfg.PublisherPublicKeys = []string{publisher.PublicKeyText()}
	host.cfg.UpdateDir = updateDir
	launches := 0
	host.launchUpdate = func(path string) error {
		launches++
		if filepath.Dir(path) != updateDir || filepath.Base(path) != name {
			t.Errorf("launcher received unexpected staged path %q", path)
		}
		if err := updater.VerifyFile(path, artifact.SHA256, artifact.Size); err != nil {
			t.Errorf("launcher received an invalid staged installer: %v", err)
		}
		return nil
	}
	host.runUpdate(notice)
	if launches != 1 {
		t.Fatalf("launch count = %d, want 1", launches)
	}
	for _, suffix := range []string{
		release.InstallerManifestSuffix,
		release.InstallerSignatureSuffix,
	} {
		if _, err := os.Stat(filepath.Join(updateDir, name) + suffix); err != nil {
			t.Fatalf("staged installer sidecar %s: %v", suffix, err)
		}
	}
}

func copyFixtureFile(t *testing.T, sourcePath, destinationPath string) {
	t.Helper()
	source, err := os.Open(sourcePath)
	if err != nil {
		t.Fatal(err)
	}
	defer source.Close()
	destination, err := os.OpenFile(destinationPath, os.O_WRONLY|os.O_CREATE|os.O_TRUNC, 0o600)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := io.Copy(destination, source); err != nil {
		destination.Close()
		t.Fatal(err)
	}
	if err := destination.Close(); err != nil {
		t.Fatal(err)
	}
}
