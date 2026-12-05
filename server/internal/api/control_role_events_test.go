package api_test

import (
	"bytes"
	"encoding/base64"
	"encoding/json"
	"net/http"
	"net/url"
	"path/filepath"
	"strconv"
	"testing"
	"time"

	"github.com/ltpara/ds-chcast/server/internal/acl"
	"github.com/ltpara/ds-chcast/server/internal/controlrole"
	"github.com/ltpara/ds-chcast/server/internal/identity"
	"github.com/ltpara/ds-chcast/server/internal/pgtest"
	"github.com/ltpara/ds-chcast/server/internal/testutil"
)

type controlEventsReply struct {
	Events        []hostEventView `json:"events"`
	Cursor        uint64          `json:"cursor"`
	DevicePolicy  json.RawMessage `json:"device_policy"`
	ControlPolicy string          `json:"control_policy"`
	Unavailable   bool            `json:"control_policy_unavailable"`
}

func controlEventsURL(t *testing.T, base string, after, serial uint64, wait int) string {
	t.Helper()
	private, _ := hostKey("control host secret")
	timestamp := time.Now().Unix()
	query := url.Values{"after": {strconv.FormatUint(after, 10)}, "control_serial": {strconv.FormatUint(serial, 10)},
		"timestamp": {strconv.FormatInt(timestamp, 10)}, "wait_ms": {strconv.Itoa(wait)}}
	query.Set("signature", identity.Sign(private, identity.HostEventsControlSubscribeMessage("devbox", after, serial, timestamp)))
	return base + "/v1/hosts/devbox/events?" + query.Encode()
}

func decodeControlEvents(t *testing.T, body []byte, issuer *acl.Issuer) (controlEventsReply, acl.ControlPolicy) {
	t.Helper()
	var reply controlEventsReply
	if err := json.Unmarshal(body, &reply); err != nil {
		t.Fatal(err)
	}
	if reply.Unavailable {
		return reply, acl.ControlPolicy{}
	}
	signed, err := base64.RawURLEncoding.DecodeString(reply.ControlPolicy)
	if err != nil {
		t.Fatal(err)
	}
	verifier := acl.NewVerifier(issuer.Name(), "device:devbox")
	if err := verifier.PinKey(issuer.KeyID(), issuer.PublicKeyText()); err != nil {
		t.Fatal(err)
	}
	policy, err := verifier.VerifyControlPolicy(signed, "devbox")
	if err != nil {
		t.Fatal(err)
	}
	return reply, policy
}

func TestControlRoleEventsAndSubscriptionBoundaries(t *testing.T) {
	issuer := newTestIssuer(t)
	s := testutil.StartWith(t, testutil.Options{AccessIssuer: issuer})
	user, err := s.Accounts.CreateUser("root", "correct horse")
	if err != nil {
		t.Fatal(err)
	}
	if _, err := s.Accounts.SetDevicePolicy("devbox", "open", 0, nil, nil, "root"); err != nil {
		t.Fatal(err)
	}
	role, err := s.Accounts.CreateControlRole("role", "Role", "", "", nil)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := s.Accounts.BindControlRole(role.ID, user.ID, "devbox", role.Revision); err != nil {
		t.Fatal(err)
	}
	if status, body := request(t, http.MethodPost, s.URL+"/v1/hosts", registerBody(t, "devbox", "control host secret", "AB12", time.Now().Unix()), testutil.ServerKey); status != http.StatusOK {
		t.Fatalf("register: %d %s", status, body)
	}
	address := controlEventsURL(t, s.URL, 0, 0, 0)
	status, body := request(t, http.MethodGet, address, "", testutil.ServerKey)
	if status != http.StatusOK {
		t.Fatalf("poll: %d %s", status, body)
	}
	first, policy := decodeControlEvents(t, body, issuer)
	if len(policy.Scopes) != 1 || policy.Scopes[0].Subject != user.ID {
		t.Fatal("event snapshot lost exact subject")
	}
	mutated, _ := url.Parse(address)
	query := mutated.Query()
	query.Set("control_serial", "9")
	mutated.RawQuery = query.Encode()
	if status, _ := request(t, http.MethodGet, mutated.String(), "", testutil.ServerKey); status != http.StatusUnauthorized {
		t.Fatal("unsigned change to role cursor accepted")
	}
	query = mutated.Query()
	query.Add("control_serial", "10")
	mutated.RawQuery = query.Encode()
	if status, _ := request(t, http.MethodGet, mutated.String(), "", testutil.ServerKey); status != http.StatusBadRequest {
		t.Fatal("ambiguous role cursor accepted")
	}
	legacy, _ := url.Parse(hostEventsURL(t, s.URL, "devbox", "control host secret", 0, time.Now().Unix(), 0))
	query = legacy.Query()
	query.Set("control_serial", "0")
	legacy.RawQuery = query.Encode()
	if status, _ := request(t, http.MethodGet, legacy.String(), "", testutil.ServerKey); status != http.StatusUnauthorized {
		t.Fatal("v1 signature replayed as v2 subscription")
	}
	// A direct Store change produces no event-hub notification. Durable state
	// must still be returned even when the in-memory cursor is ahead/restarted.
	if _, err := s.Accounts.UpdateControlRole(role.ID, role.Name, "", "", controlrole.Settings{"file_transfer": controlrole.Disable}, role.Revision); err != nil {
		t.Fatal(err)
	}
	status, body = request(t, http.MethodGet, controlEventsURL(t, s.URL, 9999, policy.Serial, 5000), "", testutil.ServerKey)
	if status != http.StatusOK {
		t.Fatalf("catchup: %d %s", status, body)
	}
	_, updated := decodeControlEvents(t, body, issuer)
	if updated.Serial <= policy.Serial || updated.Scopes[0].PermissionCeiling&8 != 0 {
		t.Fatal("durable change was hidden by event cursor")
	}
	admin := login(t, s.URL, "root", "correct horse").Token
	if status, body := request(t, http.MethodPost, s.URL+"/v1/access-kids", `{"kid":"`+issuer.KeyID()+`","reason":"test retirement"}`, admin); status != http.StatusOK {
		t.Fatalf("revoke: %d %s", status, body)
	}
	status, body = request(t, http.MethodGet, controlEventsURL(t, s.URL, first.Cursor, updated.Serial, 0), "", testutil.ServerKey)
	if status != http.StatusOK {
		t.Fatal("role signer failure blocked independent key revocations")
	}
	reply, _ := decodeControlEvents(t, body, issuer)
	if !reply.Unavailable || len(reply.Events) != 1 || reply.Events[0].Kind != "revoke" {
		t.Fatal("retired role signer lost key revocation or pretended role availability")
	}
}

func TestControlRoleEventsAcrossInstances(t *testing.T) {
	testControlRoleEventsAcrossInstances(t, testutil.Options{AccountPath: filepath.Join(t.TempDir(), "shared.db")})
}

func TestPostgresControlRoleEventsAcrossInstances(t *testing.T) {
	testControlRoleEventsAcrossInstances(t, testutil.Options{PostgresDSN: pgtest.Schema(t)})
}

func testControlRoleEventsAcrossInstances(t *testing.T, options testutil.Options) {
	t.Helper()
	issuer := newTestIssuer(t)
	options.AccessIssuer = issuer
	one := testutil.StartWith(t, options)
	two := testutil.StartWith(t, options)
	user, err := one.Accounts.CreateUser("root", "correct horse")
	if err != nil {
		t.Fatal(err)
	}
	if _, err := one.Accounts.SetDevicePolicy("devbox", "open", 0, nil, nil, "root"); err != nil {
		t.Fatal(err)
	}
	role, err := one.Accounts.CreateControlRole("role", "Role", "", "", nil)
	if err != nil {
		t.Fatal(err)
	}
	binding, err := one.Accounts.BindControlRole(role.ID, user.ID, "devbox", role.Revision)
	if err != nil {
		t.Fatal(err)
	}
	if status, body := request(t, http.MethodPost, two.URL+"/v1/hosts", registerBody(t, "devbox", "control host secret", "AB12", time.Now().Unix()), testutil.ServerKey); status != http.StatusOK {
		t.Fatalf("register second instance: %d %s", status, body)
	}
	status, body := request(t, http.MethodGet, controlEventsURL(t, two.URL, 0, 0, 0), "", testutil.ServerKey)
	if status != http.StatusOK {
		t.Fatal("initial second-instance poll failed")
	}
	_, first := decodeControlEvents(t, body, issuer)
	if err := one.Accounts.UnbindControlRole(binding.ID, binding.Revision); err != nil {
		t.Fatal(err)
	}
	status, body = request(t, http.MethodGet, controlEventsURL(t, two.URL, 99999, first.Serial, 5000), "", testutil.ServerKey)
	if status != http.StatusOK {
		t.Fatalf("cross-instance poll: %d %s", status, body)
	}
	_, second := decodeControlEvents(t, body, issuer)
	if second.Serial <= first.Serial || len(second.Scopes) != 1 || second.Scopes[0].Revision == first.Scopes[0].Revision {
		t.Fatal("another server's unbind lost its complete tombstone or failed to catch up")
	}
}

// After a database restore the host holds a serial above the database's. The
// signed v2 cursor reveals it; the server isolates the restored snapshot. A
// snapshot the server cannot sign waits for the deadline instead of spinning.
func TestControlRoleEventsRestoreAndUnavailableSigner(t *testing.T) {
	issuer := newTestIssuer(t)
	s := testutil.StartWith(t, testutil.Options{AccessIssuer: issuer})
	user, err := s.Accounts.CreateUser("root", "correct horse")
	if err != nil {
		t.Fatal(err)
	}
	if _, err := s.Accounts.SetDevicePolicy("devbox", "open", 0, nil, nil, "root"); err != nil {
		t.Fatal(err)
	}
	role, err := s.Accounts.CreateControlRole("role", "Role", "", "", nil)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := s.Accounts.BindControlRole(role.ID, user.ID, "devbox", role.Revision); err != nil {
		t.Fatal(err)
	}
	if status, body := request(t, http.MethodPost, s.URL+"/v1/hosts", registerBody(t, "devbox", "control host secret", "AB12", time.Now().Unix()), testutil.ServerKey); status != http.StatusOK {
		t.Fatalf("register: %d %s", status, body)
	}
	status, body := request(t, http.MethodGet, controlEventsURL(t, s.URL, 0, 0, 0), "", testutil.ServerKey)
	if status != http.StatusOK {
		t.Fatalf("poll: %d %s", status, body)
	}
	_, initial := decodeControlEvents(t, body, issuer)
	hostSerial := initial.Serial + 5000 // accepted before the database was rolled back
	start := time.Now()
	status, body = request(t, http.MethodGet, controlEventsURL(t, s.URL, 0, hostSerial, 5000), "", testutil.ServerKey)
	if status != http.StatusOK {
		t.Fatalf("restored poll: %d %s", status, body)
	}
	reply, _ := decodeControlEvents(t, body, issuer)
	if !reply.Unavailable || reply.ControlPolicy != "" || time.Since(start) < 4*time.Second {
		t.Fatalf("restored content was delivered or poll spun: %s", body)
	}
	if _, err := s.Accounts.UpdateControlRole(role.ID, role.Name, "", "", controlrole.Settings{"audio": controlrole.Disable}, role.Revision); err != nil {
		t.Fatal(err)
	}
	status, body = request(t, http.MethodPost, s.URL+"/v1/hosts", registerBody(t, "devbox", "control host secret", "AB12", time.Now().Unix()), testutil.ServerKey)
	if status != http.StatusOK {
		t.Fatalf("isolated registration: %d %s", status, body)
	}
	var registered struct {
		ControlPolicy string `json:"control_policy"`
	}
	if err := json.Unmarshal(body, &registered); err != nil || registered.ControlPolicy != "" {
		t.Fatalf("registration promoted restored content: %s %v", body, err)
	}
	// Recovery also blocks ordinary v1 (never-bound) account tickets and
	// shared lookup, rather than only the role-bound account's v2 tickets.
	if _, err := s.Accounts.CreateUser("never-bound", "correct horse"); err != nil {
		t.Fatal(err)
	}
	for _, name := range []string{"root", "never-bound"} {
		token := login(t, s.URL, name, "correct horse").Token
		status, body = request(t, http.MethodPost, s.URL+"/v1/access-tickets",
			ticketRequestBody(t, "devbox", bytes.Repeat([]byte{0x42}, 32), controlrole.KnownMask), token)
		if status != http.StatusServiceUnavailable {
			t.Fatalf("isolated host issued ticket for %s: %d %s", name, status, body)
		}
		status, body = request(t, http.MethodGet, s.URL+"/v1/hosts/devbox", "", token)
		if status != http.StatusForbidden {
			t.Fatalf("isolated lookup for %s: %d %s", name, status, body)
		}
	}
	status, body = request(t, http.MethodGet, s.URL+"/v1/hosts/devbox", "", testutil.ServerKey)
	if status != http.StatusForbidden {
		t.Fatalf("shared lookup bypassed recovery: %d %s", status, body)
	}
	// The independently authorized and audited break-glass route remains
	// usable while ordinary authorization is isolated.
	admin := login(t, s.URL, "root", "correct horse").Token
	status, body = request(t, http.MethodPost, s.URL+"/v1/emergency-access",
		emergencyRequestBody(t, "devbox", bytes.Repeat([]byte{0x42}, 32), bytes.Repeat([]byte{0x43}, 32),
			controlrole.KnownMask, "isolated restore recovery regression"), admin)
	if status != http.StatusCreated {
		t.Fatalf("recovery blocked audited emergency access: %d %s", status, body)
	}
	if _, err := s.Accounts.RevokeAccessKid(issuer.KeyID(), "root", "test retirement"); err != nil {
		t.Fatal(err)
	}
	start = time.Now()
	status, body = request(t, http.MethodGet, controlEventsURL(t, s.URL, 0, 0, 2500), "", testutil.ServerKey)
	if status != http.StatusOK {
		t.Fatalf("unavailable poll: %d %s", status, body)
	}
	reply, _ = decodeControlEvents(t, body, issuer)
	if elapsed := time.Since(start); !reply.Unavailable || elapsed < 2*time.Second {
		t.Fatalf("undeliverable serial answered after %v (unavailable=%v); the agent would re-poll in a tight loop", elapsed, reply.Unavailable)
	}
}
