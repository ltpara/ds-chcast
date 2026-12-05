package api_test

import (
	"bytes"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"errors"
	"net/http"
	"strings"
	"testing"
	"time"

	"github.com/ltpara/ds-chcast/server/internal/account"
	"github.com/ltpara/ds-chcast/server/internal/acl"
	"github.com/ltpara/ds-chcast/server/internal/controlrole"
	"github.com/ltpara/ds-chcast/server/internal/pgtest"
	"github.com/ltpara/ds-chcast/server/internal/testutil"
)

func TestControlRoleTicketIssuance(t *testing.T) {
	testControlRoleTicketIssuance(t, testutil.Options{})
}

func TestPostgresControlRoleTicketIssuance(t *testing.T) {
	testControlRoleTicketIssuance(t, testutil.Options{PostgresDSN: pgtest.Schema(t)})
}

func TestControlRoleHostRegistrationRequiresIssuer(t *testing.T) {
	testControlRoleHostRegistrationRequiresIssuer(t, false)
}

func TestPostgresControlRoleHostRegistrationRequiresIssuer(t *testing.T) {
	testControlRoleHostRegistrationRequiresIssuer(t, true)
}

func testControlRoleHostRegistrationRequiresIssuer(t *testing.T, postgres bool) {
	t.Helper()
	for _, mode := range []string{"missing", "revoked"} {
		t.Run(mode, func(t *testing.T) {
			options := testutil.Options{}
			if postgres {
				options.PostgresDSN = pgtest.Schema(t)
			}
			if mode == "revoked" {
				options.AccessIssuer = newTestIssuer(t)
			}
			s := testutil.StartWith(t, options)
			user, err := s.Accounts.CreateUser("root", "correct horse")
			if err != nil {
				t.Fatal(err)
			}
			if status, body := request(t, http.MethodPost, s.URL+"/v1/hosts", registerBody(t, "devbox", "host secret", "AB12", time.Now().Unix()), testutil.ServerKey); status != http.StatusOK {
				t.Fatalf("initial ordinary registration: %d %s", status, body)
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
			if mode == "revoked" {
				if _, err := s.Accounts.RevokeAccessKid(options.AccessIssuer.KeyID(), "root", "test retirement"); err != nil {
					t.Fatal(err)
				}
			}
			// A signer problem must not take the host offline: registration
			// keeps the exact base policy and omits only the role snapshot,
			// which the host treats as fail-closed for role-scoped tickets.
			for attempt := 0; attempt < 2; attempt++ {
				status, body := request(t, http.MethodPost, s.URL+"/v1/hosts", registerBody(t, "devbox", "host secret", "AB12", time.Now().Unix()), testutil.ServerKey)
				if status != http.StatusOK {
					t.Fatalf("unavailable role signer blocked registration: %d %s", status, body)
				}
				var reply struct {
					ControlPolicy string `json:"control_policy"`
					DevicePolicy  *struct {
						Mode          string `json:"mode"`
						PolicyVersion uint32 `json:"policy_version"`
					} `json:"device_policy"`
				}
				if err := json.Unmarshal(body, &reply); err != nil {
					t.Fatal(err)
				}
				if reply.ControlPolicy != "" || reply.DevicePolicy == nil || reply.DevicePolicy.Mode != "open" {
					t.Fatalf("registration signed under an unusable key or lost its base policy: %s", body)
				}
			}
			events, err := s.Accounts.AuditEventsFor(account.AuditControlRolePolicyUnavailable, 10)
			if err != nil || len(events) != 1 || events[0].Success || !strings.Contains(events[0].Detail, "devbox") {
				t.Fatalf("unavailable role snapshot was not audited once per host: %+v %v", events, err)
			}
		})
	}
}

func testControlRoleTicketIssuance(t *testing.T, options testutil.Options) {
	t.Helper()
	issuer := newTestIssuer(t)
	options.AccessIssuer = issuer
	s := testutil.StartWith(t, options)
	alice, err := s.Accounts.CreateUser("alice", "correct horse")
	if err != nil {
		t.Fatal(err)
	}
	if _, err := s.Accounts.CreateUser("bob", "correct horse"); err != nil {
		t.Fatal(err)
	}
	aliceToken := login(t, s.URL, "alice", "correct horse").Token
	bobToken := login(t, s.URL, "bob", "correct horse").Token
	if status, body := request(t, http.MethodPost, s.URL+"/v1/hosts", registerBody(t, "devbox", "host secret", "AB12", time.Now().Unix()), testutil.ServerKey); status != http.StatusOK {
		t.Fatalf("register: %d %s", status, body)
	}
	if _, err := s.Accounts.SetDevicePolicy("devbox", "open", 0, nil, nil, "root"); err != nil {
		t.Fatal(err)
	}
	role, err := s.Accounts.CreateControlRole("limited", "Limited", "", "", controlrole.Settings{"input": controlrole.Disable, "audio": controlrole.Enable})
	if err != nil {
		t.Fatal(err)
	}
	binding, err := s.Accounts.BindControlRole(role.ID, alice.ID, "devbox", role.Revision)
	if err != nil {
		t.Fatal(err)
	}
	registerPolicy := func(managed bool) acl.ControlPolicy {
		t.Helper()
		status, body := request(t, http.MethodPost, s.URL+"/v1/hosts", registerBody(t, "devbox", "host secret", "AB12", time.Now().Unix()), testutil.ServerKey)
		if status != http.StatusOK {
			t.Fatalf("register signed role snapshot: %d %s", status, body)
		}
		var reply struct {
			ControlPolicy string          `json:"control_policy"`
			DevicePolicy  json.RawMessage `json:"device_policy"`
		}
		if err := json.Unmarshal(body, &reply); err != nil {
			t.Fatal(err)
		}
		if managed != (len(reply.DevicePolicy) != 0 && string(reply.DevicePolicy) != "null") {
			t.Fatal("registration base policy did not match the durable complete role snapshot")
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
			t.Fatalf("actual registration snapshot signature: %v", err)
		}
		if len(policy.Scopes) != 1 || policy.Scopes[0].Subject != alice.ID {
			t.Fatal("registration omitted or confused the exact stable account subject")
		}
		return policy
	}
	issue := func(token string, requested uint32) (acl.Ticket, string) {
		t.Helper()
		status, body := request(t, http.MethodPost, s.URL+"/v1/access-tickets", ticketRequestBody(t, "devbox", bytes.Repeat([]byte{0x42}, 32), requested), token)
		if status != http.StatusCreated {
			t.Fatalf("issue role ticket: %d %s", status, body)
		}
		var reply struct {
			Ticket      string `json:"ticket"`
			Permissions uint32 `json:"permissions"`
			Revision    string `json:"control_role_revision"`
		}
		if err := json.Unmarshal(body, &reply); err != nil {
			t.Fatal(err)
		}
		signed, err := base64.RawURLEncoding.DecodeString(reply.Ticket)
		if err != nil {
			t.Fatal(err)
		}
		verifier := acl.NewVerifier(issuer.Name(), "device:devbox")
		if err := verifier.PinKey(issuer.KeyID(), issuer.PublicKeyText()); err != nil {
			t.Fatal(err)
		}
		ticket, err := verifier.Verify(signed, time.Now())
		if err != nil {
			t.Fatal(err)
		}
		if ticket.Permissions != reply.Permissions {
			t.Fatal("API metadata disagrees with the signed permissions")
		}
		if ticket.ControlRoleRevision != [32]byte{} {
			if signed[0] != acl.ControlRoleFormatVersion || reply.Revision != hex.EncodeToString(ticket.ControlRoleRevision[:]) {
				t.Fatal("role revision metadata disagrees with the v2 ticket")
			}
		} else if signed[0] != acl.FormatVersion || reply.Revision != "" {
			t.Fatal("an unrelated account received a role-bound ticket")
		}
		return ticket, reply.Revision
	}
	first, revision := issue(aliceToken, 7)
	if first.Permissions != 6 || first.ControlRoleRevision == [32]byte{} {
		t.Fatalf("role limits did not reach the signed ticket: %+v", first)
	}
	policy := registerPolicy(true)
	if policy.Scopes[0].Revision != first.ControlRoleRevision || policy.Scopes[0].PermissionCeiling&7 != 6 {
		t.Fatal("actual signed host registration and account ticket disagree")
	}
	if again := registerPolicy(true); again.Serial != policy.Serial || again.Scopes[0] != policy.Scopes[0] {
		t.Fatal("ordinary renewal allocated a new serial or changed a role context")
	}
	unrelated, _ := issue(bobToken, 7)
	if unrelated.Permissions != 7 || unrelated.ControlRoleRevision != [32]byte{} {
		t.Fatal("another account's normal ticket changed")
	}
	notRequested, _ := issue(aliceToken, 0)
	if notRequested.Permissions != 0 {
		t.Fatal("role enable widened the viewer's actual requested/consented mask")
	}
	if _, err := s.Accounts.UpdateControlRole(role.ID, role.Name, "changed", "", controlrole.Settings{"input": controlrole.Disable, "clipboard": controlrole.Disable}, role.Revision); err != nil {
		t.Fatal(err)
	}
	changed, nextRevision := issue(aliceToken, 7)
	if changed.Permissions != 4 || nextRevision == revision {
		t.Fatal("role update did not change signed context and permissions")
	}
	changedPolicy := registerPolicy(true)
	if changedPolicy.Serial <= policy.Serial || changedPolicy.Scopes[0].Revision != changed.ControlRoleRevision {
		t.Fatal("role mutation did not deliver a matching durable serial and signed subject context")
	}
	if err := s.Accounts.UnbindControlRole(binding.ID, binding.Revision); err != nil {
		t.Fatal(err)
	}
	unbound, unboundRevision := issue(aliceToken, 7)
	unboundPolicy := registerPolicy(true)
	if unbound.Permissions != 7 || unboundRevision == "" || unbound.ControlRoleRevision != unboundPolicy.Scopes[0].Revision ||
		unboundPolicy.Serial <= changedPolicy.Serial || unboundPolicy.Scopes[0].Revision == changed.ControlRoleRevision {
		t.Fatal("unbind omitted the known subject, silently reverted to v1, or revived an old ticket context")
	}
	// These two actions require input. A hard cap containing only the actions
	// cannot advertise them after canonical policy evaluation removed input.
	if err := s.Accounts.SetSessionPermissionCap("alice", 0x3000); err != nil {
		t.Fatal(err)
	}
	dependent, _ := issue(aliceToken, 0x3000)
	dependentPolicy := registerPolicy(true)
	if dependent.Permissions != 0 || dependentPolicy.Scopes[0].PermissionCeiling != 0 || dependent.ControlRoleRevision != dependentPolicy.Scopes[0].Revision {
		t.Fatal("signed ticket advertised dependent actions removed by the canonical hard-cap policy")
	}
	if err := s.Accounts.SetSessionPermissionCap("alice", 0); err != nil {
		t.Fatal(err)
	}
	restored, _ := issue(aliceToken, 7)
	if restored.Permissions != 7 || restored.ControlRoleRevision == unbound.ControlRoleRevision {
		t.Fatal("restoring an account cap revived the old unbound ticket context")
	}
	if _, err := s.Accounts.SetDevicePolicy("devbox", "restricted", 0, []string{"bob"}, nil, "root"); err != nil {
		t.Fatal(err)
	}
	if status, body := request(t, http.MethodPost, s.URL+"/v1/access-tickets", ticketRequestBody(t, "devbox", bytes.Repeat([]byte{0x42}, 32), 7), aliceToken); status != http.StatusForbidden {
		t.Fatalf("a role binding bypassed admission: %d %s", status, body)
	}
	if err := s.Accounts.DeleteDevicePolicy("devbox"); err != nil {
		t.Fatal(err)
	}
	removedPolicy := registerPolicy(false)
	if removedPolicy.Scopes[0].PermissionCeiling != 0 || removedPolicy.Scopes[0].Disabled != controlrole.KnownMask {
		t.Fatal("unmanagement registration dropped its known subject or failed to sign deny-all state")
	}
	if status, body := request(t, http.MethodPost, s.URL+"/v1/access-tickets", ticketRequestBody(t, "devbox", bytes.Repeat([]byte{0x42}, 32), 7), aliceToken); status != http.StatusConflict {
		t.Fatalf("unmanaged role ticket fallback: %d %s", status, body)
	}
	if status, body := request(t, http.MethodGet, s.URL+"/v1/hosts/devbox", "", aliceToken); status != http.StatusForbidden {
		t.Fatalf("lookup silently bypassed unmanaged role requirements: %d %s", status, body)
	}
	// Historical role state fails closed only for its own subjects. A
	// never-bound account and the management key keep unmanaged lookup.
	for name, token := range map[string]string{"never-bound account": bobToken, "management key": testutil.ServerKey} {
		if status, body := request(t, http.MethodGet, s.URL+"/v1/hosts/devbox", "", token); status != http.StatusOK {
			t.Fatalf("role history on an unmanaged device locked out the %s: %d %s", name, status, body)
		}
	}
}

func TestControlRoleBindingRequiresManagedDevice(t *testing.T) {
	s := testutil.StartWith(t, testutil.Options{AccessIssuer: newTestIssuer(t)})
	user, err := s.Accounts.CreateUser("root", "correct horse")
	if err != nil {
		t.Fatal(err)
	}
	role, err := s.Accounts.CreateControlRole("role", "Role", "", "", nil)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := s.Accounts.BindControlRole(role.ID, user.ID, "devbox", role.Revision); !errors.Is(err, account.ErrControlRoleDeviceUnmanaged) {
		t.Fatalf("bound an unmanaged device: %v", err)
	}
	// The refused binding left no role state that could change registration.
	status, body := request(t, http.MethodPost, s.URL+"/v1/hosts", registerBody(t, "devbox", "host secret", "AB12", time.Now().Unix()), testutil.ServerKey)
	if status != http.StatusOK || strings.Contains(string(body), "control_policy\"") {
		t.Fatalf("refused binding changed registration: %d %s", status, body)
	}
}
