package account

import (
	"testing"

	"github.com/ltpara/ds-chcast/server/internal/pgtest"
)

func TestAlarmHostFilterIsCaseInsensitive(t *testing.T) {
	store := controlRoleTestStore(t)
	testAlarmHostFilterIsCaseInsensitive(t, store)
}

func TestPostgresAlarmHostFilterIsCaseInsensitive(t *testing.T) {
	store, err := OpenPostgres(pgtest.Schema(t))
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { store.Close() })
	testAlarmHostFilterIsCaseInsensitive(t, store)
}

func testAlarmHostFilterIsCaseInsensitive(t *testing.T, store *Store) {
	t.Helper()
	for _, id := range []string{"Mixed-Host_A", "other-host", "Mixed-HostXA"} {
		if err := store.AppendAudit(AuditEvent{Username: "-", Action: AuditHostDenied, HostID: id, Detail: "denied", EventKey: "denial-" + id}); err != nil {
			t.Fatal(err)
		}
	}
	for _, id := range []string{"mixed-host_a", "MIXED-HOST_A", "Mixed-Host_A", " mixed-host_a "} {
		alarms, err := store.AlarmEventsForFilterBefore("", AlarmFilter{HostID: id}, 0, 20)
		if err != nil {
			t.Fatal(err)
		}
		if len(alarms) != 1 || alarms[0].HostID != "Mixed-Host_A" {
			t.Fatalf("case-insensitive exact filter %q returned %+v", id, alarms)
		}
	}
	alarms, err := store.AlarmEventsForFilterBefore("", AlarmFilter{HostID: "absent"}, 0, 20)
	if err != nil || len(alarms) != 0 {
		t.Fatalf("absent host filter: %+v %v", alarms, err)
	}
}

func TestControlRoleDefinitionAlarmIsIndependentFromAdminRoles(t *testing.T) {
	store := controlRoleTestStore(t)
	for _, action := range []string{AuditControlRoleCreate, AuditControlRoleUpdate, AuditControlRoleDelete} {
		if err := store.AppendAudit(AuditEvent{Username: "root", Action: action, Success: true, Detail: "control role definition"}); err != nil {
			t.Fatal(err)
		}
		if err := store.AppendAudit(AuditEvent{Username: "root", Action: action, Success: false, Detail: "rejected"}); err != nil {
			t.Fatal(err)
		}
	}
	if err := store.AppendAudit(AuditEvent{Username: "root", Action: AuditRoleUpdate, Success: true, Detail: "admin role definition"}); err != nil {
		t.Fatal(err)
	}
	controls, err := store.AlarmEventsForFilterBefore("", AlarmFilter{Code: "control_role_definition_changed"}, 0, 20)
	if err != nil || len(controls) != 3 {
		t.Fatalf("control definition alarms: %+v %v", controls, err)
	}
	admins, err := store.AlarmEventsForFilterBefore("", AlarmFilter{Code: "admin_access_changed"}, 0, 20)
	if err != nil || len(admins) != 1 {
		t.Fatalf("control definitions were mislabeled as Admin Role authority changes: %+v %v", admins, err)
	}
}
