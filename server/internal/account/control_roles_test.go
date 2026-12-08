package account

import (
	"database/sql"
	"errors"
	"path/filepath"
	"reflect"
	"strings"
	"sync"
	"testing"

	"github.com/ltpara/ds-chcast/server/internal/controlrole"
	"github.com/ltpara/ds-chcast/server/internal/dbmetric"
	"github.com/ltpara/ds-chcast/server/internal/pgtest"
	"github.com/ltpara/ds-chcast/server/internal/schemamig"
)

func controlRoleTestStore(t *testing.T) *Store {
	t.Helper()
	store, err := Open(filepath.Join(t.TempDir(), "control-roles.db"))
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { store.Close() })
	return store
}

func TestControlRoleStoreLifecycleAndIsolation(t *testing.T) {
	testControlRoleStoreLifecycle(t, controlRoleTestStore(t))
}

func TestPostgresControlRoleStoreLifecycleAndIsolation(t *testing.T) {
	store, err := OpenPostgres(pgtest.Schema(t))
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { store.Close() })
	testControlRoleStoreLifecycle(t, store)
}

func TestControlRoleAccountGroupBindingsFollowMembership(t *testing.T) {
	testControlRoleAccountGroupBindingsFollowMembership(t, controlRoleTestStore(t))
}

func TestPostgresControlRoleAccountGroupBindingsFollowMembership(t *testing.T) {
	store, err := OpenPostgres(pgtest.Schema(t))
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { store.Close() })
	testControlRoleAccountGroupBindingsFollowMembership(t, store)
}

func testControlRoleAccountGroupBindingsFollowMembership(t *testing.T, store *Store) {
	t.Helper()
	alice, err := store.CreateUser("alice", "correct horse")
	if err != nil {
		t.Fatal(err)
	}
	bob, err := store.CreateUser("bob", "battery staple")
	if err != nil {
		t.Fatal(err)
	}
	group, err := store.CreateGroup("operators", "Operators", "", 0, 0)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := store.AddGroupMember(group.ID, alice.Username, RoleReadonly); err != nil {
		t.Fatal(err)
	}
	if _, err := store.SetDevicePolicy("eastbox", DevicePolicyOpen, 0, nil, nil, "root"); err != nil {
		t.Fatal(err)
	}
	role, err := store.CreateControlRole("restricted", "Restricted", "", "", controlrole.Settings{"input": controlrole.Disable})
	if err != nil {
		t.Fatal(err)
	}
	binding, err := store.BindControlRoleGroupBy("operator", role.ID, group.ID, "eastbox", role.Revision)
	if err != nil {
		t.Fatal(err)
	}
	if rows, err := store.ControlRoleGroupBindings(group.ID, "eastbox"); err != nil || len(rows) != 1 || rows[0].ID != binding.ID {
		t.Fatalf("group binding list: %+v %v", rows, err)
	}
	limits := controlrole.Limits{Host: controlrole.KnownMask, Consent: controlrole.KnownMask}
	checkBound := func(userID string, want bool) ControlRoleSnapshot {
		t.Helper()
		snapshot, err := store.ResolveControlRoles(userID, "eastbox", 0, limits)
		if err != nil {
			t.Fatal(err)
		}
		if (len(snapshot.Bindings) != 0) != want || (snapshot.Result.Decisions[0].State == controlrole.Disable) != want {
			t.Fatalf("group binding state for %s: %+v", userID, snapshot)
		}
		return snapshot
	}
	aliceBefore := checkBound(alice.ID, true)
	checkBound(bob.ID, false)
	if _, err := store.AddGroupMember(group.ID, bob.Username, RoleReadonly); err != nil {
		t.Fatal(err)
	}
	bobJoined := checkBound(bob.ID, true)
	policy, err := store.ControlRoleHostPolicy("eastbox")
	if err != nil || policy == nil {
		t.Fatalf("read materialized policy after member add: %+v %v", policy, err)
	}
	foundBob := false
	for _, scope := range policy.Scopes {
		foundBob = foundBob || scope.Subject == bob.ID && scope.Revision == bobJoined.Revision
	}
	if !foundBob || bobJoined.Revision == "" || aliceBefore.Revision == "" {
		t.Fatalf("new member did not receive an atomic current host scope: %+v", policy.Scopes)
	}
	if err := store.RemoveGroupMember(group.ID, bob.Username); err != nil {
		t.Fatal(err)
	}
	bobRemoved := checkBound(bob.ID, false)
	if bobRemoved.Revision == bobJoined.Revision {
		t.Fatal("removed group member retained the prior role revision")
	}
	if _, err := store.DeleteAccountGroupWithRevocations(group.ID); err != nil {
		t.Fatal(err)
	}
	checkBound(alice.ID, false)
	if rows, err := store.ControlRoleGroupBindings("", "eastbox"); err != nil || len(rows) != 0 {
		t.Fatalf("deleted group retained bindings: %+v %v", rows, err)
	}
	if known, err := store.KnownControlRoleSubject(alice.ID, "eastbox"); err != nil || !known {
		t.Fatalf("group deletion lost subject tombstone history: %v %v", known, err)
	}
}

func testControlRoleStoreLifecycle(t *testing.T, store *Store) {
	t.Helper()
	alice, err := store.CreateUser("alice", "correct horse")
	if err != nil {
		t.Fatal(err)
	}
	bob, err := store.CreateUser("bob", "battery staple")
	if err != nil {
		t.Fatal(err)
	}
	parent, err := store.CreateControlRole("parent", "Parent", "base", "", controlrole.Settings{"audio": controlrole.Enable, "input": controlrole.Disable})
	if err != nil {
		t.Fatal(err)
	}
	child, err := store.CreateControlRole("child", "Child", "inherited", "parent", controlrole.Settings{"input": controlrole.Enable})
	if err != nil {
		t.Fatal(err)
	}
	if err := store.DeleteControlRole(parent.ID, parent.Revision); !errors.Is(err, ErrControlRoleInUse) {
		t.Fatalf("deleted referenced parent: %v", err)
	}
	if _, err := store.BindControlRole(child.ID, alice.ID, "eastbox", child.Revision); !errors.Is(err, ErrControlRoleDeviceUnmanaged) {
		t.Fatalf("bound a device that is not centrally managed: %v", err)
	}
	if policy, err := store.ControlRoleHostPolicy("eastbox"); err != nil || policy != nil {
		t.Fatalf("refused binding left host role state: %+v %v", policy, err)
	}
	if known, err := store.KnownControlRoleSubject(alice.ID, "eastbox"); err != nil || known {
		t.Fatalf("refused binding left a subject history: %v %v", known, err)
	}
	if _, err := store.SetDevicePolicy("eastbox", DevicePolicyOpen, 0, nil, nil, "root"); err != nil {
		t.Fatal(err)
	}
	if _, err := store.BindControlRole(child.ID, alice.ID, "eastbox", "stale"); !errors.Is(err, ErrControlRoleRevisionConflict) {
		t.Fatalf("bound stale incarnation: %v", err)
	}
	binding, err := store.BindControlRole(child.ID, alice.ID, "eastbox", child.Revision)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := store.BindControlRole(child.ID, alice.ID, "eastbox", child.Revision); !errors.Is(err, ErrControlRoleBindingExists) {
		t.Fatalf("duplicate binding: %v", err)
	}
	if err := store.DeleteControlRole(child.ID, child.Revision); !errors.Is(err, ErrControlRoleInUse) {
		t.Fatalf("deleted bound role: %v", err)
	}
	limits := controlrole.Limits{Host: controlrole.KnownMask, Consent: controlrole.KnownMask}
	first, err := store.ResolveControlRoles(alice.ID, "eastbox", 0, limits)
	if err != nil {
		t.Fatal(err)
	}
	if first.Result.Permissions != 5 || len(first.Bindings) != 1 || first.Bindings[0].ID != binding.ID {
		t.Fatalf("bound result: %+v", first)
	}
	other, err := store.ResolveControlRoles(bob.ID, "eastbox", 0, limits)
	if err != nil {
		t.Fatal(err)
	}
	if other.Result.Permissions != 0 || len(other.Bindings) != 0 || other.Digest == first.Digest {
		t.Fatalf("cross-account scope leaked: %+v", other)
	}
	otherPeer, err := store.ResolveControlRoles(alice.ID, "westbox", 0, limits)
	if err != nil {
		t.Fatal(err)
	}
	if otherPeer.Result.Permissions != 0 || otherPeer.Digest == first.Digest {
		t.Fatalf("cross-device scope leaked: %+v", otherPeer)
	}
	before := first.Generation
	if _, err := store.CreateControlRole("broken", "Broken", "", "missing", nil); !errors.Is(err, controlrole.ErrInvalid) {
		t.Fatalf("missing parent accepted: %v", err)
	}
	after, err := store.ResolveControlRoles(alice.ID, "eastbox", 0, limits)
	if err != nil {
		t.Fatal(err)
	}
	if after.Generation != before || after.Digest != first.Digest {
		t.Fatal("failed graph mutation changed generation or snapshot")
	}
	parent, err = store.UpdateControlRole(parent.ID, "Parent", "changed", "", controlrole.Settings{"audio": controlrole.Disable}, parent.Revision)
	if err != nil {
		t.Fatal(err)
	}
	changed, err := store.ResolveControlRoles(alice.ID, "eastbox", 0, limits)
	if err != nil {
		t.Fatal(err)
	}
	if changed.Result.Permissions != 1 || changed.Digest == first.Digest {
		t.Fatalf("parent mutation did not affect child: %+v", changed)
	}
	if err := store.UnbindControlRole(binding.ID, "old-binding"); !errors.Is(err, ErrControlRoleRevisionConflict) {
		t.Fatalf("stale unbind accepted: %v", err)
	}
	if err := store.UnbindControlRole(binding.ID, binding.Revision); err != nil {
		t.Fatal(err)
	}
	replacement, err := store.BindControlRole(child.ID, alice.ID, "eastbox", child.Revision)
	if err != nil {
		t.Fatal(err)
	}
	if replacement.ID == binding.ID || replacement.Revision == binding.Revision {
		t.Fatal("recreated binding reused incarnation")
	}
	if err := store.UnbindControlRole(binding.ID, binding.Revision); !errors.Is(err, ErrUnknownControlRoleBinding) {
		t.Fatalf("old binding removed replacement: %v", err)
	}
	if err := store.UnbindControlRole(replacement.ID, replacement.Revision); err != nil {
		t.Fatal(err)
	}
	if err := store.DeleteControlRole(child.ID, child.Revision); err != nil {
		t.Fatal(err)
	}
	recreated, err := store.CreateControlRole(child.ID, "Recreated", "", "", nil)
	if err != nil {
		t.Fatal(err)
	}
	if recreated.Revision == child.Revision {
		t.Fatal("recreated role reused revision")
	}
	if _, err := store.UpdateControlRole(child.ID, "Stale", "", "", nil, child.Revision); !errors.Is(err, ErrControlRoleRevisionConflict) {
		t.Fatalf("stale edit changed recreated role: %v", err)
	}
	if _, err := store.ResolveControlRoles("missing-user", "eastbox", 0, limits); !errors.Is(err, ErrUnknownUser) {
		t.Fatalf("unknown subject resolved: %v", err)
	}
	// Exactly the two successful binds and unbinds are audited; refused,
	// stale and duplicate attempts rolled back with their transactions.
	for action, ids := range map[string][]string{
		AuditControlRoleBind:   {replacement.ID, binding.ID},
		AuditControlRoleUnbind: {replacement.ID, binding.ID},
	} {
		events, err := store.AuditEventsFor(action, 20)
		if err != nil || len(events) != len(ids) {
			t.Fatalf("%s audit records: %+v %v", action, events, err)
		}
		for index, event := range events {
			if !event.Success || event.Username != "system" || event.HostID != "eastbox" ||
				!strings.Contains(event.Detail, ids[index]) || !strings.Contains(event.Detail, alice.ID) {
				t.Fatalf("%s audit lacks actor, host, subject or binding: %+v", action, event)
			}
		}
	}
	alarms, err := store.AlarmEventsForFilterBefore("", AlarmFilter{Code: "control_role_binding_changed"}, 0, 20)
	if err != nil || len(alarms) != 4 {
		t.Fatalf("binding changes did not raise access alarms: %+v %v", alarms, err)
	}
}

func TestControlRoleConcurrentGraphEdits(t *testing.T) {
	path := filepath.Join(t.TempDir(), "concurrent.db")
	testControlRoleConcurrentGraphEdits(t, func() (*Store, error) { return Open(path) })
}

func TestPostgresControlRoleConcurrentGraphEdits(t *testing.T) {
	dsn := pgtest.Schema(t)
	testControlRoleConcurrentGraphEdits(t, func() (*Store, error) { return OpenPostgres(dsn) })
}

func testControlRoleConcurrentGraphEdits(t *testing.T, open func() (*Store, error)) {
	t.Helper()
	first, err := open()
	if err != nil {
		t.Fatal(err)
	}
	defer first.Close()
	second, err := open()
	if err != nil {
		t.Fatal(err)
	}
	defer second.Close()
	a, err := first.CreateControlRole("a", "A", "", "", nil)
	if err != nil {
		t.Fatal(err)
	}
	b, err := first.CreateControlRole("b", "B", "", "", nil)
	if err != nil {
		t.Fatal(err)
	}
	start := make(chan struct{})
	results := make(chan error, 2)
	var workers sync.WaitGroup
	for _, mutation := range []struct {
		store  *Store
		role   ControlRole
		parent string
	}{{first, a, "b"}, {second, b, "a"}} {
		workers.Add(1)
		go func() {
			defer workers.Done()
			<-start
			_, err := mutation.store.UpdateControlRole(mutation.role.ID, mutation.role.Name, "", mutation.parent, nil, mutation.role.Revision)
			results <- err
		}()
	}
	close(start)
	workers.Wait()
	close(results)
	success, invalid := 0, 0
	for err := range results {
		if err == nil {
			success++
		} else if errors.Is(err, controlrole.ErrInvalid) {
			invalid++
		} else {
			t.Fatalf("unexpected concurrent graph error: %v", err)
		}
	}
	if success != 1 || invalid != 1 {
		t.Fatalf("concurrent cycle was not prevented: success=%d invalid=%d", success, invalid)
	}
	roles, err := first.ListControlRoles()
	if err != nil {
		t.Fatal(err)
	}
	if err := validateControlRoleGraph(roles); err != nil {
		t.Fatalf("stored inheritance graph is invalid: %v", err)
	}
	current, err := first.ControlRole("a")
	if err != nil {
		t.Fatal(err)
	}
	start = make(chan struct{})
	results = make(chan error, 2)
	for _, store := range []*Store{first, second} {
		workers.Add(1)
		go func() {
			defer workers.Done()
			<-start
			_, err := store.UpdateControlRole("a", "Edited", "", current.ParentID, nil, current.Revision)
			results <- err
		}()
	}
	close(start)
	workers.Wait()
	close(results)
	success, conflicts := 0, 0
	for err := range results {
		if err == nil {
			success++
		} else if errors.Is(err, ErrControlRoleRevisionConflict) {
			conflicts++
		} else {
			t.Fatal(err)
		}
	}
	if success != 1 || conflicts != 1 {
		t.Fatalf("two writers accepted one revision: success=%d conflicts=%d", success, conflicts)
	}
}

func TestMigration34ControlRolesPreservePriorState(t *testing.T) {
	path := filepath.Join(t.TempDir(), "v33.db")
	db, err := dbmetric.OpenSQLite("control-role-migration", path)
	if err != nil {
		t.Fatal(err)
	}
	defer db.Close()
	if _, err := schemamig.Run(db, "schema_migrations", accountMigrations[:33]); err != nil {
		t.Fatal(err)
	}
	testMigration34ControlRolesPreservePriorState(t, db, func() (*Store, error) { return Open(path) }, func() error { _, err := schemamig.Run(db, "schema_migrations", accountMigrations[:33]); return err })
}

func TestPostgresMigration34ControlRolesPreservePriorState(t *testing.T) {
	dsn := pgtest.Schema(t)
	db, err := dbmetric.OpenPostgres("control-role-migration", dsn)
	if err != nil {
		t.Fatal(err)
	}
	defer db.Close()
	if _, err := schemamig.RunPostgres(db, "schema_migrations", accountPostgresMigrations[:33]); err != nil {
		t.Fatal(err)
	}
	testMigration34ControlRolesPreservePriorState(t, db, func() (*Store, error) { return OpenPostgres(dsn) }, func() error {
		_, err := schemamig.RunPostgres(db, "schema_migrations", accountPostgresMigrations[:33])
		return err
	})
}

func testMigration34ControlRolesPreservePriorState(t *testing.T, db *sql.DB, open func() (*Store, error), oldBinary func() error) {
	t.Helper()
	if _, err := db.Exec(`INSERT INTO users(id,username,role,password_hash,created_at) VALUES('root','root','admin','',1234)`); err != nil {
		t.Fatal(err)
	}
	if _, err := db.Exec(`INSERT INTO admin_roles(id,name,description,permissions,builtin,created_at,updated_at,revision)
		VALUES('existing','Existing','preserve','devices.read',0,1234,5678,'existing-revision')`); err != nil {
		t.Fatal(err)
	}
	store, err := open()
	if err != nil {
		t.Fatal(err)
	}
	role, err := store.AdminRole("existing")
	if err != nil {
		t.Fatal(err)
	}
	created, err := store.CreateControlRole("new", "New", "", "", controlrole.Settings{"input": controlrole.Disable})
	if err != nil {
		t.Fatal(err)
	}
	store.Close()
	reopened, err := open()
	if err != nil {
		t.Fatal(err)
	}
	defer reopened.Close()
	unchanged, err := reopened.AdminRole("existing")
	if err != nil {
		t.Fatal(err)
	}
	if !reflect.DeepEqual(role, unchanged) {
		t.Fatal("migration changed the existing Admin Role")
	}
	saved, err := reopened.ControlRole(created.ID)
	if err != nil {
		t.Fatal(err)
	}
	if !reflect.DeepEqual(created, saved) {
		t.Fatal("reopen changed Control Role state")
	}
	if err := oldBinary(); err == nil {
		t.Fatal("older binary accepted newer schema")
	}
}

func TestControlRolePermissionsDoNotLockOutPriorNamedManager(t *testing.T) {
	store := controlRoleTestStore(t)
	root, err := store.CreateUser("root", "correct horse")
	if err != nil {
		t.Fatal(err)
	}
	legacy, err := store.CreateAdminRole("legacy-manager", "Legacy manager", "", AccountManagementPermissions())
	if err != nil {
		t.Fatal(err)
	}
	if _, err := store.BindRole(root.Username, legacy.ID, RoleScopeGlobal, "", ""); err != nil {
		t.Fatal(err)
	}
	if _, err := store.SetRole(root.Username, RoleUser); err != nil {
		t.Fatalf("adding runtime role keys disqualified prior full governance: %v", err)
	}
	updated, err := store.UpdateAdminRole(legacy.ID, "Renamed legacy manager", "", legacy.Permissions, legacy.Revision)
	if err != nil {
		t.Fatalf("prior manager cannot retain its existing governance role: %v", err)
	}
	permissions, err := store.EffectiveConsolePermissions(root.ID, "", "", "")
	if err != nil {
		t.Fatal(err)
	}
	if permissions[PermissionControlRolesRead] || permissions[PermissionControlRolesWrite] {
		t.Fatal("prior explicit permission list silently gained new Control Role powers")
	}
	reduced := []string{}
	for _, key := range updated.Permissions {
		if key != PermissionAccountsWrite {
			reduced = append(reduced, key)
		}
	}
	if _, err := store.UpdateAdminRole(updated.ID, updated.Name, "", reduced, updated.Revision); !errors.Is(err, ErrLastManagementAdmin) {
		t.Fatalf("new runtime module weakened existing last-management protection: %v", err)
	}
}

func TestPostgresControlRoleBackupRestore(t *testing.T) {
	dsn := pgtest.Schema(t)
	store, err := OpenPostgres(dsn)
	if err != nil {
		t.Fatal(err)
	}
	user, err := store.CreateUser("backup-user", "correct horse")
	if err != nil {
		store.Close()
		t.Fatal(err)
	}
	parent, err := store.CreateControlRole("parent", "Parent", "restore", "", controlrole.Settings{"input": controlrole.Disable, "audio": controlrole.Enable})
	if err != nil {
		store.Close()
		t.Fatal(err)
	}
	child, err := store.CreateControlRole("child", "Child", "restore", "parent", nil)
	if err != nil {
		store.Close()
		t.Fatal(err)
	}
	if _, err := store.SetDevicePolicy("eastbox", DevicePolicyOpen, 0, nil, nil, "root"); err != nil {
		store.Close()
		t.Fatal(err)
	}
	binding, err := store.BindControlRole(child.ID, user.ID, "eastbox", child.Revision)
	if err != nil {
		store.Close()
		t.Fatal(err)
	}
	limits := controlrole.Limits{Host: controlrole.KnownMask, Consent: controlrole.KnownMask}
	before, err := store.ResolveControlRoles(user.ID, "eastbox", controlrole.KnownMask, limits)
	if err != nil {
		store.Close()
		t.Fatal(err)
	}
	policyBefore, err := store.ControlRoleHostPolicy("eastbox")
	if err != nil {
		store.Close()
		t.Fatal(err)
	}
	if err := store.Close(); err != nil {
		t.Fatal(err)
	}
	// The helper only replaces the schema it created for this exact test,
	// using real pg_dump/pg_restore and the supplied isolated loopback DSN.
	pgtest.BackupRestore(t, dsn)
	restored, err := OpenPostgres(dsn)
	if err != nil {
		t.Fatal(err)
	}
	defer restored.Close()
	after, err := restored.ResolveControlRoles(user.ID, "eastbox", controlrole.KnownMask, limits)
	if err != nil {
		t.Fatal(err)
	}
	if !reflect.DeepEqual(before, after) {
		t.Fatal("restore changed generation, binding incarnation or scoped snapshot")
	}
	policyAfter, err := restored.ControlRoleHostPolicy("eastbox")
	if err != nil || !reflect.DeepEqual(policyBefore, policyAfter) {
		t.Fatal("pg_dump/pg_restore changed the durable host serial or retained subjects")
	}
	savedParent, err := restored.ControlRole(parent.ID)
	if err != nil {
		t.Fatal(err)
	}
	if !reflect.DeepEqual(parent, savedParent) {
		t.Fatal("restore changed role definition")
	}
	if _, err := restored.UpdateControlRole(parent.ID, parent.Name, "post restore", "", controlrole.Settings{"input": controlrole.Disable, "audio": controlrole.Disable}, parent.Revision); err != nil {
		t.Fatal(err)
	}
	changed, err := restored.ResolveControlRoles(user.ID, "eastbox", controlrole.KnownMask, limits)
	if err != nil {
		t.Fatal(err)
	}
	if changed.Digest == after.Digest || changed.Generation <= after.Generation || changed.Result.Permissions&4 != 0 {
		t.Fatal("restored parent edit did not invalidate child's effective snapshot")
	}
	if err := restored.UnbindControlRole(binding.ID, binding.Revision); err != nil {
		t.Fatal(err)
	}
}

func TestControlRoleScopeDigestIgnoresUnrelatedDefinitions(t *testing.T) {
	store := controlRoleTestStore(t)
	user, err := store.CreateUser("root", "correct horse")
	if err != nil {
		t.Fatal(err)
	}
	role, err := store.CreateControlRole("bound", "Bound", "", "", controlrole.Settings{"input": controlrole.Disable})
	if err != nil {
		t.Fatal(err)
	}
	if _, err := store.SetDevicePolicy("eastbox", DevicePolicyOpen, 0, nil, nil, "root"); err != nil {
		t.Fatal(err)
	}
	if _, err := store.BindControlRole(role.ID, user.ID, "eastbox", role.Revision); err != nil {
		t.Fatal(err)
	}
	limits := controlrole.Limits{Host: controlrole.KnownMask, Consent: controlrole.KnownMask}
	before, err := store.ResolveControlRoles(user.ID, "eastbox", 3, limits)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := store.CreateControlRole("unrelated", "Unrelated", "", "", controlrole.Settings{"audio": controlrole.Disable}); err != nil {
		t.Fatal(err)
	}
	after, err := store.ResolveControlRoles(user.ID, "eastbox", 3, limits)
	if err != nil {
		t.Fatal(err)
	}
	if after.Generation <= before.Generation || after.Digest != before.Digest {
		t.Fatal("unrelated role mutation changed the subject's authorization identity")
	}
}
