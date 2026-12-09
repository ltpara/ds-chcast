package account

import (
	"errors"
	"strings"
	"testing"
	"time"

	"github.com/ltpara/ds-chcast/server/internal/controlrole"
	"github.com/ltpara/ds-chcast/server/internal/pgtest"
)

func TestControlRoleReceiptPersistence(t *testing.T) {
	testControlRoleReceiptPersistence(t, controlRoleTestStore(t))
}

func TestPostgresControlRoleReceiptPersistence(t *testing.T) {
	store, err := OpenPostgres(pgtest.Schema(t))
	if err != nil {
		t.Fatal(err)
	}
	defer store.Close()
	testControlRoleReceiptPersistence(t, store)
}

func testControlRoleReceiptPersistence(t *testing.T, store *Store) {
	t.Helper()
	store.now = func() time.Time { return time.UnixMilli(1_800_000_000_000).UTC() }
	alice, err := store.CreateUser("alice", "correct horse")
	if err != nil {
		t.Fatal(err)
	}
	if _, err := store.SetDevicePolicy("eastbox", DevicePolicyOpen, 0, nil, nil, "root"); err != nil {
		t.Fatal(err)
	}
	role, err := store.CreateControlRole("role", "Role", "", "", controlrole.Settings{"input": controlrole.Disable})
	if err != nil {
		t.Fatal(err)
	}
	if _, err := store.BindControlRole(role.ID, alice.ID, "eastbox", role.Revision); err != nil {
		t.Fatal(err)
	}
	policy, err := store.ControlRoleHostPolicy("eastbox")
	if err != nil || len(policy.Scopes) != 1 {
		t.Fatalf("policy: %+v %v", policy, err)
	}
	receipt := controlrole.Receipt{Version: 1, Subject: alice.ID, Revision: policy.Scopes[0].Revision, PolicySerial: policy.Serial,
		RuntimeID: strings.Repeat("a", 32), Sequence: 2, SourceHead: strings.Repeat("b", 64), State: "complete", Resources: []controlrole.ReceiptResource{}}
	first, err := store.RecordControlRoleReceipt("eastbox", "device-key", receipt)
	if err != nil || !first.Current || !first.Changed || first.Digest == "" {
		t.Fatalf("first receipt: %+v %v", first, err)
	}
	duplicate, err := store.RecordControlRoleReceipt("eastbox", "device-key", receipt)
	if err != nil || duplicate.Changed || duplicate.Digest != first.Digest || duplicate.ReportedAtMS != first.ReportedAtMS {
		t.Fatalf("duplicate: %+v %v", duplicate, err)
	}
	changed := receipt
	changed.SourceHead = strings.Repeat("c", 64)
	if _, err := store.RecordControlRoleReceipt("eastbox", "device-key", changed); !errors.Is(err, ErrControlRoleReceiptConflict) {
		t.Fatalf("same sequence replaced its source: %v", err)
	}
	if _, err := store.RecordControlRoleReceipt("otherbox", "device-key", receipt); !errors.Is(err, ErrControlRoleReceiptConflict) {
		t.Fatalf("cross-host receipt: %v", err)
	}
	changed = receipt
	changed.Subject = "another-account"
	if _, err := store.RecordControlRoleReceipt("eastbox", "device-key", changed); !errors.Is(err, ErrControlRoleReceiptConflict) {
		t.Fatalf("cross-account receipt: %v", err)
	}
	changed = receipt
	changed.PolicySerial++
	if _, err := store.RecordControlRoleReceipt("eastbox", "device-key", changed); !errors.Is(err, ErrControlRoleReceiptConflict) {
		t.Fatalf("future receipt: %v", err)
	}
	if _, err := store.UpdateControlRole(role.ID, role.Name, "", "", controlrole.Settings{"audio": controlrole.Disable}, role.Revision); err != nil {
		t.Fatal(err)
	}
	late, err := store.RecordControlRoleReceipt("eastbox", "device-key", receipt)
	if err != nil || late.Current || late.Changed {
		t.Fatalf("old complete receipt became current after a role change: %+v %v", late, err)
	}
	policy, err = store.ControlRoleHostPolicy("eastbox")
	if err != nil {
		t.Fatal(err)
	}
	// A new policy version can report the same journal runtime, subject and
	// sequence. It must coexist with the historical receipt.
	receipt.PolicySerial = policy.Serial
	receipt.Revision = policy.Scopes[0].Revision
	newVersion, err := store.RecordControlRoleReceipt("eastbox", "device-key", receipt)
	if err != nil || !newVersion.Current || !newVersion.Changed || newVersion.Digest == first.Digest {
		t.Fatalf("new policy version sharing sequence was not persisted: %+v %v", newVersion, err)
	}
	newDuplicate, err := store.RecordControlRoleReceipt("eastbox", "device-key", receipt)
	if err != nil || newDuplicate.Changed || newDuplicate.Digest != newVersion.Digest || newDuplicate.ReportedAtMS != newVersion.ReportedAtMS {
		t.Fatalf("new policy duplicate: %+v %v", newDuplicate, err)
	}
	changed = receipt
	changed.SourceHead = strings.Repeat("c", 64)
	if _, err := store.RecordControlRoleReceipt("eastbox", "device-key", changed); !errors.Is(err, ErrControlRoleReceiptConflict) {
		t.Fatalf("same new policy version accepted a different digest: %v", err)
	}
	receipts, err := store.ControlRoleReceipts("eastbox", alice.ID, 100)
	if err != nil || len(receipts) != 2 {
		t.Fatalf("same-sequence receipt query: %+v %v", receipts, err)
	}
	if !receipts[0].Current || receipts[0].PolicySerial != newVersion.PolicySerial || receipts[1].Current || receipts[1].PolicySerial != first.PolicySerial {
		t.Fatalf("same-time receipt ordering/current flags: %+v", receipts)
	}

	receipt.Sequence++
	receipt.State = "cleanup_pending"
	receipt.Resources = []controlrole.ReceiptResource{{Session: strings.Repeat("d", 32), Revision: first.Revision,
		PolicySerial: first.PolicySerial, ID: 65, Kind: 8, State: "pending", EvidenceDigest: strings.Repeat("e", 64)}}
	pending, err := store.RecordControlRoleReceipt("eastbox", "device-key", receipt)
	if err != nil || !pending.Current || !pending.Changed || pending.State != "cleanup_pending" {
		t.Fatalf("current pending receipt: %+v %v", pending, err)
	}

	bob, err := store.CreateUser("bob", "correct horse")
	if err != nil {
		t.Fatal(err)
	}
	currentRole, err := store.ControlRole(role.ID)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := store.BindControlRole(role.ID, bob.ID, "eastbox", currentRole.Revision); err != nil {
		t.Fatal(err)
	}
	policy, err = store.ControlRoleHostPolicy("eastbox")
	if err != nil {
		t.Fatal(err)
	}
	// Historical receipts for separate known subjects can share all the other
	// sort fields. The unfiltered host query must still have a stable total order.
	for _, subject := range []string{alice.ID, bob.ID} {
		tied := receipt
		tied.Subject = subject
		tied.PolicySerial = policy.Serial
		tied.Revision = strings.Repeat("f", 64)
		tied.Sequence = 99
		tied.State = "complete"
		tied.Resources = []controlrole.ReceiptResource{}
		if _, err := store.RecordControlRoleReceipt("eastbox", "device-key", tied); err != nil {
			t.Fatalf("record tied historical receipt for %s: %v", subject, err)
		}
	}
	allReceipts, err := store.ControlRoleReceipts("eastbox", "", 100)
	if err != nil {
		t.Fatal(err)
	}
	var tiedSubjects []string
	for _, item := range allReceipts {
		if item.Sequence == 99 && item.Revision == strings.Repeat("f", 64) {
			tiedSubjects = append(tiedSubjects, item.Subject)
		}
	}
	if strings.Join(tiedSubjects, ",") != bob.ID+","+alice.ID {
		t.Fatalf("same-time cross-subject receipt order: %v", tiedSubjects)
	}
}
