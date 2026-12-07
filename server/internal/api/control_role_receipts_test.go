package api_test

import (
	"encoding/json"
	"net/http"
	"strings"
	"testing"
	"time"

	"github.com/ltpara/ds-chcast/server/internal/account"
	"github.com/ltpara/ds-chcast/server/internal/controlrole"
	"github.com/ltpara/ds-chcast/server/internal/identity"
	"github.com/ltpara/ds-chcast/server/internal/testutil"
)

func TestControlRoleReceiptDeviceSignatureAndOriginalState(t *testing.T) {
	s := testutil.Start(t)
	const host = "eastbox"
	const secret = "control receipt host secret"
	if status, body := request(t, http.MethodPost, s.URL+"/v1/hosts", registerBody(t, host, secret, "AB12", time.Now().Unix()), testutil.ServerKey); status != http.StatusOK {
		t.Fatalf("register: %d %s", status, body)
	}
	alice, err := s.Accounts.CreateUser("alice", "correct horse")
	if err != nil {
		t.Fatal(err)
	}
	if _, err := s.Accounts.SetDevicePolicy(host, account.DevicePolicyOpen, 0, nil, nil, "root"); err != nil {
		t.Fatal(err)
	}
	role, err := s.Accounts.CreateControlRole("role", "Role", "", "", controlrole.Settings{"input": controlrole.Disable})
	if err != nil {
		t.Fatal(err)
	}
	if _, err := s.Accounts.BindControlRole(role.ID, alice.ID, host, role.Revision); err != nil {
		t.Fatal(err)
	}
	policy, err := s.Accounts.ControlRoleHostPolicy(host)
	if err != nil {
		t.Fatal(err)
	}
	receipt := controlrole.Receipt{Version: 1, Subject: alice.ID, Revision: policy.Scopes[0].Revision, PolicySerial: policy.Serial,
		RuntimeID: strings.Repeat("a", 32), Sequence: 1, SourceHead: strings.Repeat("b", 64), State: "cleanup_pending",
		Resources: []controlrole.ReceiptResource{{Session: strings.Repeat("c", 32), Revision: policy.Scopes[0].Revision, PolicySerial: policy.Serial,
			ID: 65, Kind: 8, State: "pending", EvidenceDigest: strings.Repeat("d", 64)}}}
	key, _ := hostKey(secret)
	encoded, err := controlrole.CanonicalReceipt(receipt)
	if err != nil {
		t.Fatal(err)
	}
	now := time.Now().Unix()
	requestBody := func(value controlrole.Receipt, timestamp int64, signature string) string {
		return mustJSON(t, map[string]any{"receipt": value, "timestamp": timestamp, "signature": signature})
	}
	endpoint := s.URL + "/v1/hosts/" + host + "/control-role/receipt"
	signature := identity.Sign(key, identity.HostControlRoleReceiptMessage(host, encoded, now))
	body := requestBody(receipt, now, signature)
	if status, raw := request(t, http.MethodPost, endpoint, body, ""); status != http.StatusUnauthorized {
		t.Fatalf("unsigned host credential: %d %s", status, raw)
	}
	if status, raw := request(t, http.MethodPost, endpoint, requestBody(receipt, now, identity.Sign(key, identity.HostClientStrategyReceiptMessage(host, encoded, now))), testutil.ServerKey); status != http.StatusUnauthorized {
		t.Fatalf("cross-domain signature: %d %s", status, raw)
	}
	if status, raw := request(t, http.MethodPost, endpoint, requestBody(receipt, now-3600, signature), testutil.ServerKey); status != http.StatusUnauthorized {
		t.Fatalf("old signature: %d %s", status, raw)
	}
	changed := receipt
	changed.State = "complete"
	if status, raw := request(t, http.MethodPost, endpoint, requestBody(changed, now, signature), testutil.ServerKey); status != http.StatusBadRequest {
		t.Fatalf("pending resource became complete: %d %s", status, raw)
	}
	var first account.ControlRoleReceipt
	for repeat := 0; repeat < 2; repeat++ {
		status, raw := request(t, http.MethodPost, endpoint, body, testutil.ServerKey)
		if status != http.StatusOK {
			t.Fatalf("receipt: %d %s", status, raw)
		}
		var got account.ControlRoleReceipt
		if err := json.Unmarshal(raw, &got); err != nil {
			t.Fatal(err)
		}
		if !got.Current || got.State != "cleanup_pending" || got.Digest == "" {
			t.Fatalf("receipt state: %+v", got)
		}
		if repeat == 0 {
			first = got
		} else if got.Digest != first.Digest || got.ReportedAtMS != first.ReportedAtMS {
			t.Fatal("duplicate changed durable acknowledgment")
		}
	}
}
