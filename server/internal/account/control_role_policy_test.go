package account

import (
	"database/sql"
	"encoding/hex"
	"errors"
	"fmt"
	"github.com/ltpara/ds-chcast/server/internal/acl"
	"path/filepath"
	"reflect"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/ltpara/ds-chcast/server/internal/controlrole"
	"github.com/ltpara/ds-chcast/server/internal/dbmetric"
	"github.com/ltpara/ds-chcast/server/internal/pgtest"
	"github.com/ltpara/ds-chcast/server/internal/schemamig"
)

func TestControlRoleHostPolicyLifecycle(t *testing.T) {
	testControlRoleHostPolicyLifecycle(t, controlRoleTestStore(t))
}

func TestPostgresControlRoleHostPolicyLifecycle(t *testing.T) {
	store, err := OpenPostgres(pgtest.Schema(t))
	if err != nil {
		t.Fatal(err)
	}
	defer store.Close()
	testControlRoleHostPolicyLifecycle(t, store)
}

func testControlRoleHostPolicyLifecycle(t *testing.T, store *Store) {
	t.Helper()
	if _, err := store.CreateUser("root", "correct horse"); err != nil {
		t.Fatal(err)
	}
	alice, err := store.CreateUser("alice", "correct horse")
	if err != nil {
		t.Fatal(err)
	}
	bob, err := store.CreateUser("bob", "correct horse")
	if err != nil {
		t.Fatal(err)
	}
	for _, peer := range []string{"eastbox", "westbox"} {
		if _, err := store.SetDevicePolicy(peer, DevicePolicyOpen, 0, nil, nil, "root"); err != nil {
			t.Fatal(err)
		}
	}
	read := func(peer string) *ControlRoleHostPolicy {
		t.Helper()
		policy, err := store.ControlRoleHostPolicy(peer)
		if err != nil {
			t.Fatal(err)
		}
		return policy
	}
	if read("eastbox") != nil {
		t.Fatal("never-bound host gained a role policy")
	}
	role, err := store.CreateControlRole("alice-role", "Alice", "", "", controlrole.Settings{"input": controlrole.Disable})
	if err != nil {
		t.Fatal(err)
	}
	bobRole, err := store.CreateControlRole("bob-role", "Bob", "", "", controlrole.Settings{"audio": controlrole.Disable})
	if err != nil {
		t.Fatal(err)
	}
	var aliceBindings []ControlRoleBinding
	for _, peer := range []string{"eastbox", "westbox"} {
		binding, err := store.BindControlRole(role.ID, alice.ID, peer, role.Revision)
		if err != nil {
			t.Fatal(err)
		}
		aliceBindings = append(aliceBindings, binding)
	}
	if _, err := store.BindControlRole(bobRole.ID, bob.ID, "eastbox", bobRole.Revision); err != nil {
		t.Fatal(err)
	}
	scope := func(policy *ControlRoleHostPolicy, id string) ControlRolePolicyScope {
		t.Helper()
		for _, record := range policy.Scopes {
			if record.Subject == id {
				return record
			}
		}
		t.Fatalf("complete policy omitted known subject %s", id)
		return ControlRolePolicyScope{}
	}
	first, firstWest := read("eastbox"), read("westbox")
	aliceBefore, bobBefore := scope(first, alice.ID), scope(first, bob.ID)
	if aliceBefore.PermissionCeiling&1 != 0 || aliceBefore.State != "bound" {
		t.Fatal("role disable did not reach durable policy")
	}
	limits := controlrole.Limits{Host: controlrole.KnownMask, Consent: controlrole.KnownMask}
	preview, err := store.ResolveControlRoles(alice.ID, "eastbox", 0, limits)
	if err != nil || preview.Revision != aliceBefore.Revision {
		t.Fatalf("requested mask changed canonical policy revision: %+v %v", preview, err)
	}
	if _, err := store.CreateControlRole("unrelated", "Unrelated", "", "", nil); err != nil {
		t.Fatal(err)
	}
	if !reflect.DeepEqual(first, read("eastbox")) || !reflect.DeepEqual(firstWest, read("westbox")) {
		t.Fatal("unrelated definition changed a host serial or subject context")
	}
	role, err = store.UpdateControlRole(role.ID, role.Name, "narrower", "", controlrole.Settings{"file_transfer": controlrole.Disable}, role.Revision)
	if err != nil {
		t.Fatal(err)
	}
	changed := read("eastbox")
	if changed.Serial <= first.Serial || read("westbox").Serial <= firstWest.Serial ||
		scope(changed, alice.ID).Revision == aliceBefore.Revision || scope(changed, bob.ID) != bobBefore {
		t.Fatal("role edit did not atomically update only affected subject revisions")
	}
	uncapped := scope(changed, alice.ID)
	if err := store.SetSessionPermissionCap("alice", 3); err != nil {
		t.Fatal(err)
	}
	capped := read("eastbox")
	if scope(capped, alice.ID).PermissionCeiling != 3 || scope(capped, bob.ID) != bobBefore {
		t.Fatal("account cap widened a known subject or changed an unrelated account")
	}
	if err := store.SetSessionPermissionCap("alice", 0); err != nil {
		t.Fatal(err)
	}
	restored := scope(read("eastbox"), alice.ID)
	if restored.PermissionCeiling != uncapped.PermissionCeiling || restored.Revision == uncapped.Revision {
		t.Fatal("cap ABA revived the old role context")
	}
	if _, err := store.SetBanned("alice", true); err != nil {
		t.Fatal(err)
	}
	banPolicy := read("eastbox")
	if record := scope(banPolicy, alice.ID); record.State != "banned" || record.PermissionCeiling != 0 || record.Disabled != controlrole.KnownMask {
		t.Fatal("ban did not persist an explicit deny-all known subject")
	}
	if _, err := store.SetBanned("alice", false); err != nil {
		t.Fatal(err)
	}
	if scope(read("eastbox"), alice.ID).Revision == restored.Revision {
		t.Fatal("ban ABA revived the pre-ban context")
	}
	if err := store.UnbindControlRole(aliceBindings[0].ID, aliceBindings[0].Revision); err != nil {
		t.Fatal(err)
	}
	unbound := read("eastbox")
	if record := scope(unbound, alice.ID); record.State != "unbound" || record.PermissionCeiling != controlrole.KnownMask || record.Revision == restored.Revision {
		t.Fatal("unbind omitted the subject or did not restore explicitly versioned inheritance")
	}
	unboundPreview, err := store.ResolveControlRoles(alice.ID, "eastbox", 7, limits)
	if err != nil || unboundPreview.Revision == "" || unboundPreview.Revision != scope(unbound, alice.ID).Revision {
		t.Fatal("unbound subject would silently fall back to a v1 context")
	}
	if err := store.UnbindControlRole(aliceBindings[0].ID, aliceBindings[0].Revision); !errors.Is(err, ErrUnknownControlRoleBinding) || !reflect.DeepEqual(unbound, read("eastbox")) {
		t.Fatal("a stale unbind mutated durable policy")
	}
	if err := store.DeleteUser("alice"); err != nil {
		t.Fatal(err)
	}
	deleted := read("eastbox")
	if record := scope(deleted, alice.ID); record.State != "deleted" || record.PermissionCeiling != 0 || record.Revision == scope(unbound, alice.ID).Revision {
		t.Fatal("account cascade erased its tombstone or left its old revision valid")
	}
	if scope(deleted, bob.ID) != bobBefore || scope(read("westbox"), alice.ID).State != "deleted" {
		t.Fatal("account deletion failed to retain all exact host/account histories")
	}
	recreated, err := store.CreateUser("alice", "correct horse")
	if err != nil {
		t.Fatal(err)
	}
	if recreated.ID == alice.ID {
		t.Fatal("account identity reused")
	}
	if _, err := store.BindControlRole(role.ID, recreated.ID, "eastbox", role.Revision); err != nil {
		t.Fatal(err)
	}
	if len(read("eastbox").Scopes) != 3 || scope(read("eastbox"), alice.ID).State != "deleted" {
		t.Fatal("recreated username removed the old stable subject's tombstone")
	}
	if err := store.DeleteDevicePolicy("eastbox"); err != nil {
		t.Fatal(err)
	}
	removed := read("eastbox")
	if removed.Managed || scope(removed, recreated.ID).PermissionCeiling != 0 || scope(removed, recreated.ID).State != "unmanaged" {
		t.Fatal("device policy removal erased role state or granted local fallback")
	}
}

func TestControlRoleHostPolicyRollback(t *testing.T) {
	testControlRoleHostPolicyRollback(t, controlRoleTestStore(t))
}

func TestPostgresControlRoleHostPolicyRollback(t *testing.T) {
	store, err := OpenPostgres(pgtest.Schema(t))
	if err != nil {
		t.Fatal(err)
	}
	defer store.Close()
	testControlRoleHostPolicyRollback(t, store)
}

func testControlRoleHostPolicyRollback(t *testing.T, store *Store) {
	t.Helper()
	user, err := store.CreateUser("root", "correct horse")
	if err != nil {
		t.Fatal(err)
	}
	if _, err := store.SetDevicePolicy("eastbox", DevicePolicyOpen, 0, nil, nil, "root"); err != nil {
		t.Fatal(err)
	}
	role, err := store.CreateControlRole("bound", "Bound", "", "", nil)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := store.BindControlRole(role.ID, user.ID, "eastbox", role.Revision); err != nil {
		t.Fatal(err)
	}
	if _, err := store.db.Exec(`UPDATE control_role_host_policies SET serial=9007199254740991 WHERE peer_id='eastbox'`); err != nil {
		t.Fatal(err)
	}
	before, err := store.ResolveControlRoles(user.ID, "eastbox", 7, controlrole.Limits{Host: controlrole.KnownMask, Consent: controlrole.KnownMask})
	if err != nil {
		t.Fatal(err)
	}
	if _, err := store.UpdateControlRole(role.ID, "Changed", "", "", controlrole.Settings{"input": controlrole.Disable}, role.Revision); err == nil {
		t.Fatal("exhausted policy serial allowed a role update without its corresponding state")
	}
	if err := store.SetSessionPermissionCap("root", 3); err != nil {
		t.Fatalf("exhausted serial blocked a narrowing cap: %v", err)
	}
	if err := store.SetSessionPermissionCap("root", 7); err == nil {
		t.Fatal("exhausted policy serial allowed a widening cap without its state")
	}
	if cap, err := store.SessionPermissionCap(user.ID); err != nil || cap != 3 {
		t.Fatalf("failed widening cap changed the account: %d %v", cap, err)
	}
	after, err := store.ResolveControlRoles(user.ID, "eastbox", 7, controlrole.Limits{Host: controlrole.KnownMask, Consent: controlrole.KnownMask})
	if err != nil || after.Revision == before.Revision {
		t.Fatal("deferred narrowing cap kept the old ticket context valid")
	}
	if store.DeferredControlRolePolicyError() == nil {
		t.Fatal("deferred refresh was not recorded")
	}
}

func TestNextControlRoleHostSerial(t *testing.T) {
	for _, item := range []struct {
		stored, now, want int64
		fails             bool
	}{
		{0, 1_700_000_000_000, 1_700_000_000_000, false},
		{5, 1_700_000_000_000, 6, false},                                 // a clock jump must not promote restored history
		{1_800_000_000_000, 1_700_000_000_000, 1_800_000_000_001, false}, // clock behind: still monotonic
		{41, 0, 42, false},
		{maxControlRoleHostSerial - 1, 0, maxControlRoleHostSerial, false},
		{maxControlRoleHostSerial, 0, 0, true},
		{-1, 0, 0, true},
	} {
		got, err := nextControlRoleHostSerial(item.stored, item.now)
		if (err != nil) != item.fails || got != item.want {
			t.Fatalf("next(%d,%d) = %d, %v", item.stored, item.now, got, err)
		}
	}
}

// A fresh process re-materializes once, so a refresh deferred before a restart
// is not lost with the in-memory retry state.
func TestControlRolePolicyRefreshAfterRestart(t *testing.T) {
	path := filepath.Join(t.TempDir(), "restart.db")
	store, err := Open(path)
	if err != nil {
		t.Fatal(err)
	}
	user, err := store.CreateUser("root", "correct horse")
	if err != nil {
		t.Fatal(err)
	}
	if _, err := store.SetDevicePolicy("eastbox", DevicePolicyOpen, 0, nil, nil, "root"); err != nil {
		t.Fatal(err)
	}
	role, err := store.CreateControlRole("bound", "Bound", "", "", nil)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := store.BindControlRole(role.ID, user.ID, "eastbox", role.Revision); err != nil {
		t.Fatal(err)
	}
	if err := store.RefreshDeferredControlRolePolicies(); err != nil {
		t.Fatal(err) // current after the commits: a no-op
	}
	before, err := store.ControlRoleHostPolicy("eastbox")
	if err != nil {
		t.Fatal(err)
	}
	// Simulate a ban whose refresh was deferred just before the process died.
	if _, err := store.db.Exec(`UPDATE users SET banned=? WHERE id=?`, true, user.ID); err != nil {
		t.Fatal(err)
	}
	store.Close()
	reopened, err := Open(path)
	if err != nil {
		t.Fatal(err)
	}
	defer reopened.Close()
	if err := reopened.RefreshDeferredControlRolePolicies(); err != nil {
		t.Fatal(err)
	}
	after, err := reopened.ControlRoleHostPolicy("eastbox")
	if err != nil || after.Serial <= before.Serial || after.Scopes[0].State != "banned" {
		t.Fatalf("restart did not re-materialize the committed state: %+v %v", after, err)
	}
}

// A verified higher host cursor isolates restored content, including missing
// histories, and ordinary mutations cannot lift that isolation.
func TestControlRoleRecoveryAcrossRestore(t *testing.T) {
	testControlRoleRecoveryAcrossRestore(t, controlRoleTestStore(t))
}
func TestPostgresControlRoleRecoveryAcrossRestore(t *testing.T) {
	store, err := OpenPostgres(pgtest.Schema(t))
	if err != nil {
		t.Fatal(err)
	}
	defer store.Close()
	testControlRoleRecoveryAcrossRestore(t, store)
}
func testControlRoleRecoveryAcrossRestore(t *testing.T, store *Store) {
	user, err := store.CreateUser("root", "correct horse")
	if err != nil {
		t.Fatal(err)
	}
	for _, peer := range []string{"eastbox", "westbox"} {
		if _, err := store.SetDevicePolicy(peer, DevicePolicyOpen, 0, nil, nil, "root"); err != nil {
			t.Fatal(err)
		}
	}
	role, err := store.CreateControlRole("bound", "Bound", "", "", nil)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := store.BindControlRole(role.ID, user.ID, "eastbox", role.Revision); err != nil {
		t.Fatal(err)
	}
	if _, err := store.db.Exec(`UPDATE control_role_host_policies SET serial=3 WHERE peer_id='eastbox'`); err != nil {
		t.Fatal(err)
	}
	if err := store.ObserveControlRoleHostPolicySerial("eastbox", uint64(time.Now().Add(48*time.Hour).UnixMilli())); !errors.Is(err, ErrControlRoleSerialUntrusted) {
		t.Fatalf("untrusted cursor: %v", err)
	}
	if err := store.CheckControlRoleHostRecovery("eastbox"); err != nil {
		t.Fatalf("untrusted cursor isolated host: %v", err)
	}
	if err := store.ObserveControlRoleHostPolicySerial("eastbox", 7); !errors.Is(err, ErrControlRoleRecoveryRequired) {
		t.Fatalf("rollback accepted: %v", err)
	}
	if _, err := store.ControlRoleHostPolicy("eastbox"); !errors.Is(err, ErrControlRoleRecoveryRequired) {
		t.Fatalf("restored snapshot readable for signing: %v", err)
	}
	if _, err := store.ControlRoleHostPolicySerial("eastbox"); !errors.Is(err, ErrControlRoleRecoveryRequired) {
		t.Fatalf("serial probe skipped isolation: %v", err)
	}
	if err := store.ObserveControlRoleHostPolicySerial("eastbox", 0); !errors.Is(err, ErrControlRoleRecoveryRequired) {
		t.Fatalf("older cursor lifted isolation: %v", err)
	}
	events, err := store.AuditEventsFor(AuditControlRoleRecoveryRequired, 10)
	if err != nil || len(events) != 1 || events[0].HostID != "eastbox" {
		t.Fatalf("rollback was not durably audited once: %+v %v", events, err)
	}
	updated, err := store.UpdateControlRole(role.ID, role.Name, "", "", controlrole.Settings{"audio": controlrole.Disable}, role.Revision)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := store.BindControlRole(updated.ID, user.ID, "westbox", updated.Revision); err != nil {
		t.Fatal(err)
	}
	if err := store.SetSessionPermissionCap("root", controlrole.KnownMask&^(1<<3)); err != nil {
		t.Fatal(err)
	}
	if err := store.RefreshDeferredControlRolePolicies(); err != nil {
		t.Fatal(err)
	}
	var serial int64
	if err := store.db.QueryRow(`SELECT serial FROM control_role_host_policies WHERE peer_id='eastbox'`).Scan(&serial); err != nil || serial != 3 {
		t.Fatalf("mutation promoted restored snapshot: %d %v", serial, err)
	}
	if err := store.CheckControlRoleHostRecovery("eastbox"); !errors.Is(err, ErrControlRoleRecoveryRequired) {
		t.Fatalf("mutation lifted isolation: %v", err)
	}
	if _, err := store.ResolveControlRoles(user.ID, "eastbox", controlrole.KnownMask, controlrole.Limits{}); !errors.Is(err, ErrControlRoleRecoveryRequired) {
		t.Fatalf("ordinary authorization skipped isolation: %v", err)
	}
	if policy, err := store.ControlRoleHostPolicy("westbox"); err != nil || policy == nil {
		t.Fatalf("isolated another host: %+v %v", policy, err)
	}
	if err := store.ObserveControlRoleHostPolicySerial("lostbox", 7); !errors.Is(err, ErrControlRoleRecoveryRequired) {
		t.Fatalf("missing history skipped isolation: %v", err)
	}
	if _, err := store.SetDevicePolicy("lostbox", DevicePolicyOpen, 0, nil, nil, "root"); err != nil {
		t.Fatal(err)
	}
	if _, err := store.BindControlRole(updated.ID, user.ID, "lostbox", updated.Revision); err != nil {
		t.Fatal(err)
	}
	if _, err := store.ControlRoleHostPolicy("lostbox"); !errors.Is(err, ErrControlRoleRecoveryRequired) {
		t.Fatalf("new binding lifted missing-history isolation: %v", err)
	}
}

// Narrowing security actions commit even when host role materialization
// fails; widening ones still fail closed. The deferred refresh is retried.
func TestControlRoleNarrowingActionsSurviveRefreshFailure(t *testing.T) {
	testControlRoleNarrowingActionsSurviveRefreshFailure(t, controlRoleTestStore(t))
}

func TestPostgresControlRoleNarrowingActionsSurviveRefreshFailure(t *testing.T) {
	store, err := OpenPostgres(pgtest.Schema(t))
	if err != nil {
		t.Fatal(err)
	}
	defer store.Close()
	testControlRoleNarrowingActionsSurviveRefreshFailure(t, store)
}

func testControlRoleNarrowingActionsSurviveRefreshFailure(t *testing.T, store *Store) {
	t.Helper()
	root, err := store.CreateUser("root", "correct horse")
	if err != nil {
		t.Fatal(err)
	}
	alice, err := store.CreateUser("alice", "correct horse")
	if err != nil {
		t.Fatal(err)
	}
	if _, err := store.CreateUser("carol", "correct horse"); err != nil {
		t.Fatal(err)
	}
	if _, err := store.SetDevicePolicy("eastbox", DevicePolicyOpen, 0, nil, nil, "root"); err != nil {
		t.Fatal(err)
	}
	role, err := store.CreateControlRole("bound", "Bound", "", "", nil)
	if err != nil {
		t.Fatal(err)
	}
	for _, id := range []string{root.ID, alice.ID} {
		if _, err := store.BindControlRole(role.ID, id, "eastbox", role.Revision); err != nil {
			t.Fatal(err)
		}
	}
	_, token, _, err := store.Login("alice", "correct horse")
	if err != nil {
		t.Fatal(err)
	}
	// An unreadable role row breaks every refresh, independent of the actions.
	if _, err := store.db.Exec(`UPDATE control_roles SET settings_json='{' WHERE id='bound'`); err != nil {
		t.Fatal(err)
	}
	stale, err := store.ControlRoleHostPolicy("eastbox")
	if err != nil {
		t.Fatal(err)
	}
	// Widening and role-definition changes fail closed and change nothing.
	if _, err := store.UpdateControlRole(role.ID, "Changed", "", "", nil, role.Revision); err == nil {
		t.Fatal("role edit committed without its host snapshot")
	}
	if _, err := store.SetDevicePolicy("westbox", DevicePolicyOpen, 0, nil, nil, "root"); err == nil {
		t.Fatal("managing a new device committed without its host snapshot")
	}
	// Narrowing actions commit.
	if err := store.SetSessionPermissionCap("root", 3); err != nil {
		t.Fatalf("cap lowering blocked by an unrelated role row: %v", err)
	}
	if _, err := store.SetDevicePolicy("eastbox", DevicePolicyRestricted, 3, []string{"root", "alice"}, nil, "root"); err != nil {
		t.Fatalf("device policy narrowing blocked by an unrelated role row: %v", err)
	}
	if _, err := store.SetBanned("alice", true); err != nil {
		t.Fatalf("ban blocked by an unrelated role row: %v", err)
	}
	if _, err := store.Authenticate(token); err == nil {
		t.Fatal("deferred ban left the account's session token valid")
	}
	if err := store.DeleteUser("carol"); err != nil {
		t.Fatalf("account deletion blocked by an unrelated role row: %v", err)
	}
	// Widening counterparts still fail closed.
	if err := store.SetSessionPermissionCap("root", 0); err == nil {
		t.Fatal("removing a cap committed without its host snapshot")
	}
	if _, err := store.SetBanned("alice", false); err == nil {
		t.Fatal("lifting a ban committed without its host snapshot")
	}
	if _, err := store.SetDevicePolicy("eastbox", DevicePolicyOpen, 3, nil, nil, "root"); err == nil {
		t.Fatal("device policy widening committed without its host snapshot")
	}
	if cap, err := store.SessionPermissionCap(root.ID); err != nil || cap != 3 {
		t.Fatalf("narrowed cap not durable: %d %v", cap, err)
	}
	if policy, _, err := store.DevicePolicy("eastbox"); err != nil || policy.Mode != DevicePolicyRestricted || policy.PermissionCeiling != 3 {
		t.Fatalf("narrowed device policy not durable: %+v %v", policy, err)
	}
	if current, err := store.ControlRoleHostPolicy("eastbox"); err != nil || !reflect.DeepEqual(stale, current) {
		t.Fatal("a failed refresh partially rewrote the host snapshot")
	}
	if store.DeferredControlRolePolicyError() == nil {
		t.Fatal("deferred refresh state was not recorded")
	}
	deferred, err := store.AuditEventsFor(AuditControlRolePolicyDeferred, 20)
	if err != nil || len(deferred) != 4 || deferred[0].Success || !strings.Contains(deferred[0].Detail, "deletion of carol") {
		t.Fatalf("deferred refreshes were not audited per action: %+v %v", deferred, err)
	}
	if err := store.RefreshDeferredControlRolePolicies(); err == nil {
		t.Fatal("retry reported success while the role row is still unreadable")
	}
	// Repair the row; the throttled retry then re-materializes everything.
	if _, err := store.db.Exec(`UPDATE control_roles SET settings_json='{}' WHERE id='bound'`); err != nil {
		t.Fatal(err)
	}
	store.controlPolicy.mu.Lock()
	store.controlPolicy.retryAt = time.Time{}
	store.controlPolicy.mu.Unlock()
	notified := map[string]uint64{}
	cancel := store.OnControlRolePolicyChange(func(changed map[string]uint64) {
		for peer, serial := range changed {
			notified[peer] = serial
		}
	})
	defer cancel()
	if err := store.RefreshDeferredControlRolePolicies(); err != nil {
		t.Fatal(err)
	}
	if store.DeferredControlRolePolicyError() != nil {
		t.Fatal("successful retry left the deferred error set")
	}
	fresh, err := store.ControlRoleHostPolicy("eastbox")
	if err != nil || fresh.Serial <= stale.Serial || notified["eastbox"] != fresh.Serial || fresh.PolicyVersion <= stale.PolicyVersion {
		t.Fatalf("retry did not deliver the committed narrowing state: %+v %v %v", fresh, notified, err)
	}
	states := map[string]ControlRolePolicyScope{}
	for _, scope := range fresh.Scopes {
		states[scope.Subject] = scope
	}
	if states[alice.ID].State != "banned" || states[alice.ID].PermissionCeiling != 0 || states[root.ID].PermissionCeiling&^3 != 0 {
		t.Fatalf("retried snapshot lost a narrowing action: %+v", fresh.Scopes)
	}
}

func TestControlRoleHostPolicyConcurrentWriters(t *testing.T) {
	path := filepath.Join(t.TempDir(), "concurrent-policy.db")
	testControlRoleHostPolicyConcurrentWriters(t, func() (*Store, error) { return Open(path) })
}

func TestPostgresControlRoleHostPolicyConcurrentWriters(t *testing.T) {
	dsn := pgtest.Schema(t)
	testControlRoleHostPolicyConcurrentWriters(t, func() (*Store, error) { return OpenPostgres(dsn) })
}

func testControlRoleHostPolicyConcurrentWriters(t *testing.T, open func() (*Store, error)) {
	t.Helper()
	first, err := open()
	if err != nil {
		t.Fatal(err)
	}
	defer first.Close()
	user, err := first.CreateUser("root", "correct horse")
	if err != nil {
		t.Fatal(err)
	}
	if _, err := first.SetDevicePolicy("eastbox", DevicePolicyOpen, 0, nil, nil, "root"); err != nil {
		t.Fatal(err)
	}
	roles := []ControlRole{}
	for _, id := range []string{"one", "two"} {
		role, err := first.CreateControlRole(id, id, "", "", nil)
		if err != nil {
			t.Fatal(err)
		}
		if _, err := first.BindControlRole(role.ID, user.ID, "eastbox", role.Revision); err != nil {
			t.Fatal(err)
		}
		roles = append(roles, role)
	}
	second, err := open()
	if err != nil {
		t.Fatal(err)
	}
	defer second.Close()
	before, err := first.ControlRoleHostPolicy("eastbox")
	if err != nil {
		t.Fatal(err)
	}
	start := make(chan struct{})
	results := make(chan error, 2)
	var workers sync.WaitGroup
	for index, store := range []*Store{first, second} {
		workers.Add(1)
		go func(store *Store, role ControlRole, key string) {
			defer workers.Done()
			<-start
			_, err := store.UpdateControlRole(role.ID, role.Name, "", "", controlrole.Settings{key: controlrole.Disable}, role.Revision)
			results <- err
		}(store, roles[index], []string{"audio", "file_transfer"}[index])
	}
	close(start)
	workers.Wait()
	close(results)
	for err := range results {
		if err != nil {
			t.Fatal(err)
		}
	}
	after, err := second.ControlRoleHostPolicy("eastbox")
	if err != nil || after.Serial < before.Serial+2 || after.Scopes[0].PermissionCeiling&12 != 0 {
		t.Fatalf("concurrent servers lost a role change or reused a serial: %+v %v", after, err)
	}
	preview, err := first.ResolveControlRoles(user.ID, "eastbox", 0, controlrole.Limits{Host: controlrole.KnownMask, Consent: controlrole.KnownMask})
	if err != nil || preview.Revision != after.Scopes[0].Revision {
		t.Fatal("ticket and complete policy disagree after concurrent writes")
	}
}

func TestMigration35ControlRolePolicies(t *testing.T) {
	path := filepath.Join(t.TempDir(), "v34.db")
	db, err := dbmetric.OpenSQLite("control-policy-migration", path)
	if err != nil {
		t.Fatal(err)
	}
	defer db.Close()
	if _, err := schemamig.Run(db, "schema_migrations", accountMigrations[:34]); err != nil {
		t.Fatal(err)
	}
	testMigration35ControlRolePolicies(t, db, func() (*Store, error) { return Open(path) }, func() error {
		_, err := schemamig.Run(db, "schema_migrations", accountMigrations[:34])
		return err
	})
}

func TestControlRoleKnownSubjectQuotaDoesNotPrune(t *testing.T) {
	store := controlRoleTestStore(t)
	user, err := store.CreateUser("root", "correct horse")
	if err != nil {
		t.Fatal(err)
	}
	role, err := store.CreateControlRole("role", "Role", "", "", nil)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := store.SetDevicePolicy("eastbox", DevicePolicyOpen, 0, nil, nil, "root"); err != nil {
		t.Fatal(err)
	}
	tx, err := store.beginControlRoleMutation()
	if err != nil {
		t.Fatal(err)
	}
	defer tx.Rollback()
	// Historical deleted accounts are a realistic capacity case. They are
	// seeded without running password hashing for 512 irrelevant credentials.
	for index := 0; index < maxControlRolePolicySubjects; index++ {
		if _, err := tx.Exec(`INSERT INTO control_role_subjects(user_id,peer_id,revision) VALUES(?,?,?)`, fmt.Sprintf("old-%03d", index), "eastbox", "history-revision"); err != nil {
			t.Fatal(err)
		}
	}
	if err := store.commitControlRoleMutation(tx); err != nil {
		t.Fatal(err)
	}
	before, err := store.ControlRoleHostPolicy("eastbox")
	if err != nil {
		t.Fatal(err)
	}
	if _, err := store.BindControlRole(role.ID, user.ID, "eastbox", role.Revision); !errors.Is(err, ErrControlRoleQuota) {
		t.Fatalf("bound another subject by dropping a tombstone: %v", err)
	}
	after, err := store.ControlRoleHostPolicy("eastbox")
	if err != nil || !reflect.DeepEqual(before, after) || len(after.Scopes) != maxControlRolePolicySubjects {
		t.Fatal("failed binding changed the complete known-subject snapshot")
	}
	bindings, err := store.ControlRoleBindings(user.ID, "eastbox")
	if err != nil || len(bindings) != 0 {
		t.Fatal("quota failure left an active binding without a deliverable complete policy")
	}
}

func TestControlRoleMissingHistoryCannotDowngradeTicket(t *testing.T) {
	store := controlRoleTestStore(t)
	user, err := store.CreateUser("root", "correct horse")
	if err != nil {
		t.Fatal(err)
	}
	role, err := store.CreateControlRole("role", "Role", "", "", nil)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := store.SetDevicePolicy("eastbox", DevicePolicyOpen, 0, nil, nil, "root"); err != nil {
		t.Fatal(err)
	}
	if _, err := store.BindControlRole(role.ID, user.ID, "eastbox", role.Revision); err != nil {
		t.Fatal(err)
	}
	if _, err := store.db.Exec(`DELETE FROM control_role_subjects WHERE user_id=? AND peer_id=?`, user.ID, "eastbox"); err != nil {
		t.Fatal(err)
	}
	if snapshot, err := store.ResolveControlRoles(user.ID, "eastbox", controlrole.KnownMask,
		controlrole.Limits{Host: controlrole.KnownMask, Consent: controlrole.KnownMask}); err == nil {
		t.Fatalf("missing history returned an apparently ordinary v1 context: %+v", snapshot)
	}
}

func TestPostgresMigration35ControlRolePolicies(t *testing.T) {
	dsn := pgtest.Schema(t)
	db, err := dbmetric.OpenPostgres("control-policy-migration", dsn)
	if err != nil {
		t.Fatal(err)
	}
	defer db.Close()
	if _, err := schemamig.RunPostgres(db, "schema_migrations", accountPostgresMigrations[:34]); err != nil {
		t.Fatal(err)
	}
	testMigration35ControlRolePolicies(t, db, func() (*Store, error) { return OpenPostgres(dsn) }, func() error {
		_, err := schemamig.RunPostgres(db, "schema_migrations", accountPostgresMigrations[:34])
		return err
	})
}

func testMigration35ControlRolePolicies(t *testing.T, db *sql.DB, open func() (*Store, error), oldBinary func() error) {
	t.Helper()
	// A first migrated history is seeded from the current clock.
	startMS := time.Now().UnixMilli()
	for _, statement := range []string{
		`INSERT INTO users(id,username,role,password_hash,created_at) VALUES('root','root','admin','',1234)`,
		`INSERT INTO control_roles(id,revision,name,settings_json,created_at,updated_at) VALUES('role','role-revision','Role','{"input":"disable"}',1234,1234)`,
		`INSERT INTO control_role_bindings(id,revision,role_id,user_id,peer_id,created_at) VALUES('binding','binding-revision','role','root','eastbox',1234)`,
	} {
		if _, err := db.Exec(statement); err != nil {
			t.Fatal(err)
		}
	}
	store, err := open()
	if err != nil {
		t.Fatal(err)
	}
	policy, err := store.ControlRoleHostPolicy("eastbox")
	if err != nil || policy == nil || policy.Serial < uint64(startMS) || len(policy.Scopes) != 1 || policy.Scopes[0].Subject != "root" {
		t.Fatalf("v34 bindings were not migrated to complete policy state: %+v %v", policy, err)
	}
	if err := store.UnbindControlRole("binding", "binding-revision"); err != nil {
		t.Fatal(err)
	}
	tombstone, err := store.ControlRoleHostPolicy("eastbox")
	if err != nil || len(tombstone.Scopes) != 1 || tombstone.Scopes[0].Revision == policy.Scopes[0].Revision {
		t.Fatal("migrated binding did not retain a new unbind context")
	}
	store.Close()
	reopened, err := open()
	if err != nil {
		t.Fatal(err)
	}
	defer reopened.Close()
	after, err := reopened.ControlRoleHostPolicy("eastbox")
	if err != nil || !reflect.DeepEqual(tombstone, after) {
		t.Fatal("restart lost the host serial or subject history")
	}
	if err := oldBinary(); err == nil {
		t.Fatal("v34 migration set accepted a v35 database")
	}
}

func TestBackupRestoreMustNotReauthorizeWithdrawnRole(t *testing.T) {
	dir := t.TempDir()
	live, err := Open(filepath.Join(dir, "live.sqlite"))
	if err != nil {
		t.Fatal(err)
	}
	defer live.Close()
	user, err := live.CreateUser("review-user", "review-only password")
	if err != nil {
		t.Fatal(err)
	}
	if _, err = live.SetDevicePolicy("reviewbox", "open", 0, nil, nil, "review-user"); err != nil {
		t.Fatal(err)
	}
	role, err := live.CreateControlRole("review-role", "Review", "", "", nil)
	if err != nil {
		t.Fatal(err)
	}
	if _, err = live.BindControlRole(role.ID, user.ID, "reviewbox", role.Revision); err != nil {
		t.Fatal(err)
	}
	initial, err := live.ControlRoleHostPolicy("reviewbox")
	if err != nil {
		t.Fatal(err)
	}
	backup := filepath.Join(dir, "backup.sqlite")
	if _, err = live.db.Exec(`VACUUM INTO ?`, backup); err != nil {
		t.Fatal(err)
	}
	if _, err = live.UpdateControlRole(role.ID, role.Name, "", "", controlrole.Settings{"file_transfer": controlrole.Disable}, role.Revision); err != nil {
		t.Fatal(err)
	}
	withdrawn, err := live.ControlRoleHostPolicy("reviewbox")
	if err != nil {
		t.Fatal(err)
	}
	issuer, err := acl.NewIssuer("review.example", "review-key", make([]byte, 32))
	if err != nil {
		t.Fatal(err)
	}
	verifier := acl.NewVerifier(issuer.Name(), "device:reviewbox")
	if err = verifier.PinKey(issuer.KeyID(), issuer.PublicKeyText()); err != nil {
		t.Fatal(err)
	}
	signedPolicy := func(state *ControlRoleHostPolicy) acl.ControlPolicy {
		p := acl.ControlPolicy{HostID: state.PeerID, Serial: state.Serial, IssuedAt: time.Now().Unix()}
		for _, scope := range state.Scopes {
			revision, e := hex.DecodeString(scope.Revision)
			if e != nil {
				t.Fatal(e)
			}
			item := acl.ControlPolicyScope{Subject: scope.Subject, Enabled: scope.Enabled, Disabled: scope.Disabled, PermissionCeiling: scope.PermissionCeiling}
			copy(item.Revision[:], revision)
			p.Scopes = append(p.Scopes, item)
		}
		signed, e := issuer.SignControlPolicy(p)
		if e != nil {
			t.Fatal(e)
		}
		verified, e := verifier.VerifyControlPolicy(signed, "reviewbox")
		if e != nil {
			t.Fatal(e)
		}
		return verified
	}
	var host acl.ControlPolicyGuard
	if err = host.Apply(signedPolicy(initial)); err != nil {
		t.Fatal(err)
	}
	if err = host.Apply(signedPolicy(withdrawn)); err != nil {
		t.Fatal(err)
	}
	const fileTransfer uint32 = 1 << 3
	if host.Snapshot().Scopes[0].PermissionCeiling&fileTransfer != 0 {
		t.Fatal("withdrawal fixture still allowed file transfer")
	}
	restored, err := Open(backup)
	if err != nil {
		t.Fatal(err)
	}
	defer restored.Close()
	if err = restored.RefreshDeferredControlRolePolicies(); err != nil {
		t.Fatal(err)
	}
	before, err := restored.ControlRoleHostPolicy("reviewbox")
	if err != nil {
		t.Fatal(err)
	}
	if err = host.Apply(signedPolicy(before)); err == nil {
		t.Fatal("host accepted regressing restored policy")
	}
	if err = restored.ObserveControlRoleHostPolicySerial("reviewbox", withdrawn.Serial); !errors.Is(err, ErrControlRoleRecoveryRequired) {
		t.Fatalf("restore not isolated: %v", err)
	}
	if _, err = restored.ControlRoleHostPolicy("reviewbox"); !errors.Is(err, ErrControlRoleRecoveryRequired) {
		t.Fatalf("restored content available for signing: %v", err)
	}
	if host.Snapshot().Scopes[0].PermissionCeiling&fileTransfer != 0 {
		t.Fatal("withdrawn permission revived")
	}
	restored.Close()
	reopened, err := Open(backup)
	if err != nil {
		t.Fatal(err)
	}
	defer reopened.Close()
	if err = reopened.RefreshDeferredControlRolePolicies(); err != nil {
		t.Fatal(err)
	}
	if _, err = reopened.ControlRoleHostPolicy("reviewbox"); !errors.Is(err, ErrControlRoleRecoveryRequired) {
		t.Fatalf("restart lifted recovery isolation: %v", err)
	}
}
