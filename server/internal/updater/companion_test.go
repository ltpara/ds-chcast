package updater

import (
	"context"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"github.com/ltpara/ds-chcast/server/internal/identity"
	"github.com/ltpara/ds-chcast/server/internal/release"
)

func signedInstallerSidecars(t *testing.T, name string, body []byte) ([]byte, []byte, string) {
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
		Version: "1.2.3",
		Size:    int64(len(body)),
		SHA256:  release.Digest(body),
		BuildID: "test",
	})
	if err != nil {
		t.Fatal(err)
	}
	signature, err := publisher.SignReleaseManifest(manifest)
	if err != nil {
		t.Fatal(err)
	}
	return manifest, []byte(signature + "\n"), publisher.PublicKeyText()
}

func TestFetchAndVerifyInstallerSidecars(t *testing.T) {
	name := "chast-1.2.3-setup.exe"
	body := []byte("installer bytes")
	manifest, signature, publicKey := signedInstallerSidecars(t, name, body)
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		switch r.URL.Path {
		case "/software/" + name + release.InstallerManifestSuffix:
			_, _ = w.Write(manifest)
		case "/software/" + name + release.InstallerSignatureSuffix:
			_, _ = w.Write(signature)
		default:
			http.NotFound(w, r)
		}
	}))
	defer srv.Close()

	dir := t.TempDir()
	artifact := filepath.Join(dir, name)
	if err := os.WriteFile(artifact, body, 0o644); err != nil {
		t.Fatal(err)
	}
	manifestPath, signaturePath, err := FetchInstallerSidecars(context.Background(), srv.Client(),
		srv.URL+"/software/"+name, artifact)
	if err != nil {
		t.Fatalf("FetchInstallerSidecars: %v", err)
	}
	verified, err := VerifyInstallerRelease(artifact, manifestPath, signaturePath, publicKey)
	if err != nil {
		t.Fatalf("VerifyInstallerRelease: %v", err)
	}
	if verified.Name != name || verified.SHA256 != release.Digest(body) {
		t.Fatalf("verified manifest = %+v", verified)
	}

	other, err := identity.GenerateServer()
	if err != nil {
		t.Fatal(err)
	}
	if _, err := VerifyInstallerRelease(artifact, manifestPath, signaturePath,
		other.PublicKeyText()); err == nil ||
		!strings.Contains(err.Error(), "does not match any pinned key") {
		t.Fatalf("wrong publisher key = %v", err)
	}
	if err := os.WriteFile(artifact, append(body, '!'), 0o644); err != nil {
		t.Fatal(err)
	}
	if _, err := VerifyInstallerRelease(artifact, manifestPath, signaturePath, publicKey); err == nil {
		t.Fatal("a changed installer verified")
	}
}

func TestFetchInstallerSidecarsFailsClosed(t *testing.T) {
	name := "chast-1.2.3-setup.exe"
	body := []byte("installer bytes")
	manifest, _, publicKey := signedInstallerSidecars(t, name, body)
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.URL.Path == "/software/"+name+release.InstallerManifestSuffix {
			_, _ = w.Write(manifest)
			return
		}
		http.NotFound(w, r)
	}))
	defer srv.Close()

	dir := t.TempDir()
	artifact := filepath.Join(dir, name)
	if err := os.WriteFile(artifact, body, 0o644); err != nil {
		t.Fatal(err)
	}
	_, _, err := FetchInstallerSidecars(context.Background(), srv.Client(),
		srv.URL+"/software/"+name, artifact)
	if err == nil || !strings.Contains(err.Error(), "signature") {
		t.Fatalf("missing signature = %v", err)
	}
	for _, path := range []string{
		artifact + release.InstallerManifestSuffix,
		artifact + release.InstallerSignatureSuffix,
	} {
		if _, statErr := os.Stat(path); !os.IsNotExist(statErr) {
			t.Fatalf("partial sidecar survived: %s", path)
		}
	}
	manifestPath := artifact + release.InstallerManifestSuffix
	signaturePath := artifact + release.InstallerSignatureSuffix
	if _, err := VerifyInstallerRelease(artifact, manifestPath, signaturePath, publicKey); err == nil {
		t.Fatal("verification accepted missing sidecars")
	}
}

func TestFetchInstallerSidecarsKeepsTheDownloadQuery(t *testing.T) {
	name := "chast-1.2.3-setup.exe"
	body := []byte("installer bytes")
	manifest, signature, _ := signedInstallerSidecars(t, name, body)
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.URL.Query().Get("token") != "release-token" {
			http.Error(w, "missing release token", http.StatusForbidden)
			return
		}
		switch r.URL.Path {
		case "/software/" + name + release.InstallerManifestSuffix:
			_, _ = w.Write(manifest)
		case "/software/" + name + release.InstallerSignatureSuffix:
			_, _ = w.Write(signature)
		default:
			http.NotFound(w, r)
		}
	}))
	defer srv.Close()

	artifact := filepath.Join(t.TempDir(), name)
	if err := os.WriteFile(artifact, body, 0o644); err != nil {
		t.Fatal(err)
	}
	if _, _, err := FetchInstallerSidecars(context.Background(), srv.Client(),
		srv.URL+"/software/"+name+"?token=release-token", artifact); err != nil {
		t.Fatalf("FetchInstallerSidecars with a query: %v", err)
	}
}
