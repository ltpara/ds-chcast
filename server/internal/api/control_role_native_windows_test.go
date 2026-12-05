package api_test

// Opt-in full S04 loopback: actual tray, its compiled Go agent and separate
// native QUIC viewers. No service, driver, physical input or desktop capture.
import (
	"crypto/ed25519"
	"crypto/rand"
	"encoding/base64"
	"encoding/json"
	"fmt"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"testing"
	"time"

	"github.com/ltpara/ds-chcast/server/internal/acl"
	"github.com/ltpara/ds-chcast/server/internal/controlrole"
	"github.com/ltpara/ds-chcast/server/internal/testutil"
)

func TestWindowsNativeControlRoleEventAcceptance(t *testing.T) {
	bin := os.Getenv("CHAST_NATIVE_BIN_DIR")
	if bin == "" {
		t.Skip("CHAST_NATIVE_BIN_DIR is not set")
	}
	bin, err := filepath.Abs(bin)
	if err != nil {
		t.Fatal(err)
	}
	for _, name := range []string{"chast-host.exe", "chast-tunnel.exe", "chast-live-viewer-probe.exe"} {
		if !nativeFile(filepath.Join(bin, name)) {
			t.Fatalf("missing native input %s", name)
		}
	}
	dir := t.TempDir()
	if root := os.Getenv("CHAST_NATIVE_ARTIFACT_DIR"); root != "" {
		dir, err = os.MkdirTemp(root, "role-event-")
		if err != nil {
			t.Fatal(err)
		}
	}
	t.Logf("artifacts: %s", dir)
	issuer := newTestIssuer(t)
	s := testutil.StartWith(t, testutil.Options{AccessIssuer: issuer})
	const peer = "rolebox"
	const password = "isolated role account password"
	const token = "isolated-role-viewer-token"
	if _, err := s.Accounts.CreateUser("root", password); err != nil {
		t.Fatal(err)
	}
	admin := login(t, s.URL, "root", password).Token
	alice, err := s.Accounts.CreateUser("alice", password)
	if err != nil {
		t.Fatal(err)
	}
	bob, err := s.Accounts.CreateUser("bob", password)
	if err != nil {
		t.Fatal(err)
	}
	aliceToken := login(t, s.URL, "alice", password).Token
	bobToken := login(t, s.URL, "bob", password).Token
	if _, err := s.Accounts.SetDevicePolicy(peer, "open", 0, nil, nil, "root"); err != nil {
		t.Fatal(err)
	}
	roleA, err := s.Accounts.CreateControlRole("alice-role", "Alice", "", "", nil)
	if err != nil {
		t.Fatal(err)
	}
	roleB, err := s.Accounts.CreateControlRole("bob-role", "Bob", "", "", nil)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := s.Accounts.BindControlRole(roleA.ID, alice.ID, peer, roleA.Revision); err != nil {
		t.Fatal(err)
	}
	if _, err := s.Accounts.BindControlRole(roleB.ID, bob.ID, peer, roleB.Revision); err != nil {
		t.Fatal(err)
	}
	listener, err := net.ListenPacket("udp4", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	port := listener.LocalAddr().(*net.UDPAddr).Port
	tunnelListener, err := net.ListenPacket("udp4", "127.0.0.1:0")
	if err != nil {
		listener.Close()
		t.Fatal(err)
	}
	tunnelAddr := tunnelListener.LocalAddr().String()
	configPath := filepath.Join(dir, "host.ini")
	policyPath := filepath.Join(dir, "host.policy.json")
	receive := filepath.Join(dir, "receive")
	if err := os.Mkdir(receive, 0700); err != nil {
		t.Fatal(err)
	}
	config := fmt.Sprintf("bind=127.0.0.1\nport=%d\ncarrier=false\nlan_discovery=false\nmax_viewers=4\nkeep_awake=false\nlock_after_session_end=false\nauto_disconnect_minutes=0\ninput=false\nclipboard=false\naudio=false\nfile_transfer=true\nterminal=false\nallow_remote_config=false\nrestart=false\nblock_input=false\nprivacy_mode=false\nmicrophone=false\ncamera=false\nrecord_incoming=false\nautostart=false\nauth_mode=password\ntoken_auth=true\ntoken_mode=reusable\ntoken=%s\ntunnel=true\nserver_url=%s\nhost_key=%s\ntunnel_id=%s\ntunnel_key=isolated-role-device-key\ntunnel_listen=%s\naccess_issuer=%s\naccess_key=%s:%s\nfile_receive_dir=%s\n",
		port, token, s.URL, testutil.ServerKey, peer, tunnelAddr, issuer.Name(), issuer.KeyID(), issuer.PublicKeyText(), receive)
	if err := os.WriteFile(configPath, []byte(config), 0600); err != nil {
		t.Fatal(err)
	}
	listener.Close()
	tunnelListener.Close()
	startHost := func(name string) *nativeProcess {
		return startNativeProcess(t, dir, name, filepath.Join(bin, "chast-host.exe"), "", "--portable", "--tray", "--config", configPath)
	}
	host := startHost("host-role-1")
	var fingerprint string
	nativeWait(t, "actual role host registers and persists its signed journal", 25*time.Second, func() bool {
		record, ok := s.Registry.Identity(peer)
		fingerprint = record.Fingerprint
		return ok && fingerprint != "" && nativeFile(policyPath) && nativeFile(policyPath+".control-policy")
	})
	verifier := acl.NewVerifier(issuer.Name(), "device:"+peer)
	if err := verifier.PinKey(issuer.KeyID(), issuer.PublicKeyText()); err != nil {
		t.Fatal(err)
	}
	readPolicy := func() acl.ControlPolicy {
		t.Helper()
		data, err := os.ReadFile(policyPath)
		if err != nil {
			t.Fatal(err)
		}
		var marker struct {
			ControlPolicy string `json:"control_policy"`
		}
		if err := json.Unmarshal(data, &marker); err != nil {
			t.Fatal(err)
		}
		signed, err := base64.RawURLEncoding.DecodeString(marker.ControlPolicy)
		if err != nil {
			t.Fatal(err)
		}
		policy, err := verifier.VerifyControlPolicy(signed, peer)
		if err != nil {
			t.Fatal(err)
		}
		return policy
	}
	initialPolicy := readPolicy()
	initialMarker, err := os.ReadFile(policyPath)
	if err != nil {
		t.Fatal(err)
	}
	issue := func(accountToken string, public ed25519.PublicKey) (string, acl.Ticket) {
		t.Helper()
		status, body := request(t, http.MethodPost, s.URL+"/v1/access-tickets", ticketRequestBody(t, peer, public, 8), accountToken)
		if status != http.StatusCreated {
			t.Fatalf("real ticket endpoint: %d %s", status, body)
		}
		var reply struct {
			Ticket string `json:"ticket"`
		}
		if err := json.Unmarshal(body, &reply); err != nil {
			t.Fatal(err)
		}
		bytes, err := base64.RawURLEncoding.DecodeString(reply.Ticket)
		if err != nil {
			t.Fatal(err)
		}
		ticket, err := verifier.Verify(bytes, time.Now())
		if err != nil || ticket.ControlRoleRevision == [32]byte{} {
			t.Fatalf("actual v2 ticket: %v", err)
		}
		return reply.Ticket, ticket
	}
	pubA, keyA, err := ed25519.GenerateKey(rand.Reader)
	if err != nil {
		t.Fatal(err)
	}
	pubB, keyB, err := ed25519.GenerateKey(rand.Reader)
	if err != nil {
		t.Fatal(err)
	}
	ticketA, decodedA := issue(aliceToken, pubA)
	ticketB, _ := issue(bobToken, pubB)
	reservedB, decodedReservedB := issue(bobToken, pubB)
	startViewer := func(name, ticket string, key ed25519.PrivateKey) (*nativeProcess, string) {
		t.Helper()
		output := filepath.Join(dir, name)
		if err := os.Mkdir(output, 0700); err != nil {
			t.Fatal(err)
		}
		input := token + "\n" + ticket + "\n" + base64.RawURLEncoding.EncodeToString(key.Seed()) + "\n"
		process := startNativeProcess(t, dir, name, filepath.Join(bin, "chast-live-viewer-probe.exe"), input, strconv.Itoa(port), fingerprint, output)
		return process, output
	}
	viewerA, outA := startViewer("alice-before", ticketA, keyA)
	nativeWait(t, "Alice's actual v2 ticket enters a real file session", 8*time.Second, func() bool { return nativeFile(filepath.Join(outA, "connected")) })
	_, outB := startViewer("bob-before", ticketB, keyB)
	nativeWait(t, "Bob's independent actual v2 ticket enters the same host", 8*time.Second, func() bool { return nativeFile(filepath.Join(outB, "connected")) })
	updateRoleB := func(settings controlrole.Settings) {
		t.Helper()
		body, _ := json.Marshal(map[string]any{"name": roleB.Name, "description": "", "parent_id": "", "settings": settings, "if_revision": roleB.Revision})
		status, response := request(t, http.MethodPut, s.URL+"/v1/control-roles/"+roleB.ID, string(body), admin)
		if status != http.StatusOK {
			t.Fatalf("real role definition update: %d %s", status, response)
		}
		if err := json.Unmarshal(response, &roleB); err != nil {
			t.Fatal(err)
		}
	}
	if time.Until(time.Unix(decodedA.ExpiresAt, 0)) < 20*time.Second || time.Until(time.Unix(decodedReservedB.ExpiresAt, 0)) < 20*time.Second {
		t.Fatal("tickets too near expiry to prove event withdrawal")
	}
	updateRoleB(controlrole.Settings{"file_transfer": controlrole.Disable})
	nativeWait(t, "server role edit closes Bob before ticket expiry", 8*time.Second, func() bool { return nativeFile(filepath.Join(outB, "disconnected")) })
	if nativeFile(filepath.Join(outA, "disconnected")) {
		t.Fatal("another account's role edit closed Alice")
	}
	policyAfter := readPolicy()
	if policyAfter.Serial <= initialPolicy.Serial {
		t.Fatal("actual agent failed to persist the event snapshot")
	}
	stale, staleOut := startViewer("bob-unused-stale", reservedB, keyB)
	nativeWait(t, "unused old-revision ticket is explicitly rejected", 8*time.Second, func() bool {
		select {
		case <-stale.done:
			return true
		default:
			return false
		}
	})
	log, _ := os.ReadFile(filepath.Join(dir, "bob-unused-stale.log"))
	if nativeFile(filepath.Join(staleOut, "connected")) || !strings.Contains(string(log), "control role revision") {
		t.Fatalf("stale ticket was not refused by its role gate: %s", log)
	}
	updateRoleB(controlrole.Settings{})
	currentB, currentDecodedB := issue(bobToken, pubB)
	nativeWait(t, "agent persists the restored Bob revision before reconnect", 8*time.Second, func() bool {
		data, err := os.ReadFile(policyPath)
		if err != nil {
			return false
		}
		var marker struct {
			ControlPolicy string `json:"control_policy"`
		}
		if json.Unmarshal(data, &marker) != nil {
			return false
		}
		signed, err := base64.RawURLEncoding.DecodeString(marker.ControlPolicy)
		if err != nil {
			return false
		}
		policy, err := verifier.VerifyControlPolicy(signed, peer)
		if err != nil {
			return false
		}
		for _, scope := range policy.Scopes {
			if scope.Subject == bob.ID {
				return scope.Revision == currentDecodedB.ControlRoleRevision
			}
		}
		return false
	})
	_, currentOut := startViewer("bob-restored", currentB, keyB)
	nativeWait(t, "fresh restored-role ticket is admitted", 8*time.Second, func() bool { return nativeFile(filepath.Join(currentOut, "connected")) })
	if nativeFile(filepath.Join(outA, "disconnected")) {
		t.Fatal("Alice did not survive both Bob mutations")
	}
	latest := readPolicy()
	host.stop(t)
	// Roll back only the main marker. The actual Go agent must restore it from
	// the authenticated journal before the restarted native host admits users.
	if err := os.WriteFile(policyPath, initialMarker, 0600); err != nil {
		t.Fatal(err)
	}
	startHost("host-role-2")
	nativeWait(t, "restarted actual agent repairs the old marker from journal", 20*time.Second, func() bool {
		data, err := os.ReadFile(policyPath)
		if err != nil {
			return false
		}
		var marker struct {
			ControlPolicy string `json:"control_policy"`
		}
		if json.Unmarshal(data, &marker) != nil {
			return false
		}
		signed, err := base64.RawURLEncoding.DecodeString(marker.ControlPolicy)
		if err != nil {
			return false
		}
		policy, err := verifier.VerifyControlPolicy(signed, peer)
		return err == nil && policy.Serial == latest.Serial
	})
	if time.Until(time.Unix(decodedReservedB.ExpiresAt, 0)) < 10*time.Second {
		t.Fatal("reserved old ticket expired before restart gate test")
	}
	staleRestart, restartOut := startViewer("bob-stale-after-restart", reservedB, keyB)
	nativeWait(t, "restarted native host rejects the unused old role context", 8*time.Second, func() bool {
		select {
		case <-staleRestart.done:
			return true
		default:
			return false
		}
	})
	log, _ = os.ReadFile(filepath.Join(dir, "bob-stale-after-restart.log"))
	if nativeFile(filepath.Join(restartOut, "connected")) || !strings.Contains(string(log), "control role revision") {
		t.Fatalf("restart did not preserve role rejection: %s", log)
	}
	viewerA.stop(t)
	t.Log("PASS: actual HTTP issuer, compiled agent event delivery/journal, native tray and QUIC viewers enforce account-specific withdrawal and restart recovery")
}
