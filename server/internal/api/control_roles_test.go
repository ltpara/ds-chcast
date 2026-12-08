package api_test

import (
	"encoding/json"
	"net/http"
	"strings"
	"testing"

	"github.com/ltpara/ds-chcast/server/internal/account"
	"github.com/ltpara/ds-chcast/server/internal/controlrole"
	"github.com/ltpara/ds-chcast/server/internal/pgtest"
	"github.com/ltpara/ds-chcast/server/internal/testutil"
)

func TestControlRoleHTTPManagementAndCAS(t *testing.T) {
	testControlRoleHTTPManagementAndCAS(t, testutil.Start(t))
}

func TestPostgresControlRoleHTTPManagementAndCAS(t *testing.T) {
	testControlRoleHTTPManagementAndCAS(t, testutil.StartWith(t, testutil.Options{PostgresDSN: pgtest.Schema(t)}))
}

func testControlRoleHTTPManagementAndCAS(t *testing.T, s *testutil.Server) {
	if _, err := s.Accounts.CreateUser("root", "correct horse"); err != nil {
		t.Fatal(err)
	}
	root := login(t, s.URL, "root", "correct horse").Token
	create := func(id, parent string, settings controlrole.Settings) account.ControlRole {
		t.Helper()
		status, body := request(t, http.MethodPost, s.URL+"/v1/control-roles", mustJSON(t, map[string]any{
			"id": id, "name": id, "parent_id": parent, "settings": settings}), root)
		if status != http.StatusCreated {
			t.Fatalf("create control role: %d %s", status, body)
		}
		var role account.ControlRole
		if err := json.Unmarshal(body, &role); err != nil {
			t.Fatal(err)
		}
		return role
	}
	parent := create("parent", "", controlrole.Settings{"input": controlrole.Disable})
	child := create("child", "parent", controlrole.Settings{"audio": controlrole.Enable})
	status, body := request(t, http.MethodGet, s.URL+"/v1/control-roles", "", root)
	if status != http.StatusOK {
		t.Fatalf("list control roles: %d %s", status, body)
	}
	var listing struct {
		Roles        []account.ControlRole    `json:"roles"`
		Capabilities []controlrole.Definition `json:"capabilities"`
	}
	if err := json.Unmarshal(body, &listing); err != nil {
		t.Fatal(err)
	}
	if len(listing.Roles) != 2 || len(listing.Capabilities) != 15 {
		t.Fatalf("role catalog: %+v", listing)
	}
	update := mustJSON(t, map[string]any{"name": "Child updated", "parent_id": "parent", "settings": controlrole.Settings{"audio": controlrole.Disable}, "if_revision": child.Revision})
	status, body = request(t, http.MethodPut, s.URL+"/v1/control-roles/child", update, root)
	if status != http.StatusOK {
		t.Fatalf("update control role: %d %s", status, body)
	}
	var updated account.ControlRole
	if err := json.Unmarshal(body, &updated); err != nil {
		t.Fatal(err)
	}
	if updated.Revision == child.Revision {
		t.Fatal("HTTP update did not change revision")
	}
	if status, body := request(t, http.MethodPut, s.URL+"/v1/control-roles/child", update, root); status != http.StatusConflict {
		t.Fatalf("stale update: %d %s", status, body)
	}
	if status, body := request(t, http.MethodDelete, s.URL+"/v1/control-roles/parent?if_revision="+parent.Revision, "", root); status != http.StatusConflict {
		t.Fatalf("deleted parent with children: %d %s", status, body)
	}
	if status, body := request(t, http.MethodDelete, s.URL+"/v1/control-roles/child", "", root); status != http.StatusBadRequest {
		t.Fatalf("delete without revision: %d %s", status, body)
	}
	for _, invalid := range []string{
		`{"id":"bad","id":"other","name":"Bad"}`,
		`{"id":"bad","name":"Bad","settings":{"input":"enable","input":"disable"}}`,
		`{"id":"bad","name":"Bad","settings":{"unknown":"enable"}}`,
		`{"id":"bad","name":"Bad","parent_id":"bad"}`,
		`{"id":"bad","name":"Bad","parent_id":"missing"}`,
		`{"id":"bad","name":"Bad","permissions":["accounts.write"]}`,
	} {
		if status, body := request(t, http.MethodPost, s.URL+"/v1/control-roles", invalid, root); status != http.StatusBadRequest {
			t.Fatalf("invalid role request accepted: %d %s input=%s", status, body, invalid)
		}
	}
	if status, body := request(t, http.MethodDelete, s.URL+"/v1/control-roles/child?if_revision="+updated.Revision, "", root); status != http.StatusNoContent {
		t.Fatalf("delete child: %d %s", status, body)
	}
	recreated := create("child", "", controlrole.Settings{})
	if recreated.Revision == updated.Revision {
		t.Fatal("HTTP recreate reused role incarnation")
	}
	if status, body := request(t, http.MethodDelete, s.URL+"/v1/control-roles/child?if_revision="+updated.Revision, "", root); status != http.StatusConflict {
		t.Fatalf("stale delete removed recreated role: %d %s", status, body)
	}
	// Audits record what changed, not only which role.
	created, err := s.Accounts.AuditEventsFor(account.AuditControlRoleCreate, 10)
	if err != nil || len(created) != 3 {
		t.Fatalf("create audits: %+v %v", created, err)
	}
	if detail := created[len(created)-2].Detail; !strings.Contains(detail, `parent="parent"`) || !strings.Contains(detail, "audio=enable") ||
		!strings.Contains(detail, child.Revision) {
		t.Fatalf("create audit omitted parent, settings or revision: %s", detail)
	}
	updates, err := s.Accounts.AuditEventsFor(account.AuditControlRoleUpdate, 10)
	if err != nil || len(updates) != 1 {
		t.Fatalf("update audits: %+v %v", updates, err)
	}
	if detail := updates[0].Detail; !strings.Contains(detail, "audio enable->disable") || !strings.Contains(detail, `name "child"->"Child updated"`) ||
		!strings.Contains(detail, "from "+child.Revision) || len(detail) > 1024 {
		t.Fatalf("update audit omitted the changed settings: %s", detail)
	}
}

func TestControlRoleHTTPPermissionsAreIndependentAndUnscoped(t *testing.T) {
	testControlRoleHTTPPermissionsAreIndependentAndUnscoped(t, testutil.Start(t))
}

func TestControlRoleBindingHTTPManagementAndPermissions(t *testing.T) {
	s := testutil.Start(t)
	if _, err := s.Accounts.CreateUser("root", "correct horse"); err != nil {
		t.Fatal(err)
	}
	if _, err := s.Accounts.CreateUser("alice", "correct horse"); err != nil {
		t.Fatal(err)
	}
	root := login(t, s.URL, "root", "correct horse").Token
	if _, err := s.Accounts.SetDevicePolicy("managed-box", account.DevicePolicyOpen, 0, nil, nil, "root"); err != nil {
		t.Fatal(err)
	}
	status, body := request(t, http.MethodPost, s.URL+"/v1/control-roles", `{"id":"binding-role","name":"Binding role","settings":{"input":"disable"}}`, root)
	if status != http.StatusCreated {
		t.Fatalf("create role: %d %s", status, body)
	}
	var role account.ControlRole
	if err := json.Unmarshal(body, &role); err != nil {
		t.Fatal(err)
	}
	status, body = request(t, http.MethodPost, s.URL+"/v1/control-role-bindings", mustJSON(t, map[string]any{
		"role_id": role.ID, "username": "alice", "peer_id": "managed-box", "if_role_revision": role.Revision,
	}), root)
	if status != http.StatusCreated {
		t.Fatalf("create binding by username: %d %s", status, body)
	}
	var binding account.ControlRoleBinding
	if err := json.Unmarshal(body, &binding); err != nil {
		t.Fatal(err)
	}
	if binding.UserID == "" || binding.Username != "alice" || binding.PeerID != "managed-box" {
		t.Fatalf("unexpected binding: %+v", binding)
	}
	status, body = request(t, http.MethodGet, s.URL+"/v1/control-role-bindings?peer_id=managed-box", "", root)
	if status != http.StatusOK || !strings.Contains(string(body), binding.ID) {
		t.Fatalf("list bindings: %d %s", status, body)
	}
	if status, body = request(t, http.MethodDelete, s.URL+"/v1/control-role-bindings/"+binding.ID+"?if_revision=stale", "", root); status != http.StatusConflict {
		t.Fatalf("stale unbind: %d %s", status, body)
	}
	if status, body = request(t, http.MethodDelete, s.URL+"/v1/control-role-bindings/"+binding.ID+"?if_revision="+binding.Revision, "", root); status != http.StatusNoContent {
		t.Fatalf("unbind: %d %s", status, body)
	}
	if status, body = request(t, http.MethodGet, s.URL+"/v1/control-role-bindings", "", root); status != http.StatusOK || strings.Contains(string(body), binding.ID) {
		t.Fatalf("binding remained after unbind: %d %s", status, body)
	}
	group, err := s.Accounts.CreateGroup("control-operators", "Control operators", "", 0, 0)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := s.Accounts.AddGroupMember(group.ID, "alice", account.RoleReadonly); err != nil {
		t.Fatal(err)
	}
	status, body = request(t, http.MethodPost, s.URL+"/v1/control-role-group-bindings", mustJSON(t, map[string]any{
		"role_id": role.ID, "group_id": group.ID, "peer_id": "managed-box", "if_role_revision": role.Revision,
	}), root)
	if status != http.StatusCreated {
		t.Fatalf("create account group binding: %d %s", status, body)
	}
	var groupBinding account.ControlRoleGroupBinding
	if err := json.Unmarshal(body, &groupBinding); err != nil {
		t.Fatal(err)
	}
	status, body = request(t, http.MethodGet, s.URL+"/v1/control-role-group-bindings?peer_id=managed-box", "", root)
	if status != http.StatusOK || !strings.Contains(string(body), groupBinding.ID) {
		t.Fatalf("list account group bindings: %d %s", status, body)
	}
	if status, body = request(t, http.MethodDelete, s.URL+"/v1/control-role-group-bindings/"+groupBinding.ID+"?if_revision="+groupBinding.Revision, "", root); status != http.StatusNoContent {
		t.Fatalf("remove account group binding: %d %s", status, body)
	}
}

func TestPostgresControlRoleHTTPPermissionsAreIndependentAndUnscoped(t *testing.T) {
	testControlRoleHTTPPermissionsAreIndependentAndUnscoped(t, testutil.StartWith(t, testutil.Options{PostgresDSN: pgtest.Schema(t)}))
}

func testControlRoleHTTPPermissionsAreIndependentAndUnscoped(t *testing.T, s *testutil.Server) {
	for _, name := range []string{"root", "reader", "writer", "admin-role-manager", "ordinary"} {
		if _, err := s.Accounts.CreateUser(name, "correct horse"); err != nil {
			t.Fatal(err)
		}
	}
	root := login(t, s.URL, "root", "correct horse").Token
	for _, test := range []struct{ user, id, permission string }{
		{"reader", "control-reader", account.PermissionControlRolesRead},
		{"writer", "control-writer", account.PermissionControlRolesWrite},
		{"admin-role-manager", "admin-manager", account.PermissionRolesWrite},
	} {
		role := createNamedRole(t, s.URL, root, test.id, test.permission)
		bindNamedRole(t, s.URL, root, test.user, role.ID, account.RoleScopeGlobal, "", "")
	}
	reader := login(t, s.URL, "reader", "correct horse").Token
	writer := login(t, s.URL, "writer", "correct horse").Token
	manager := login(t, s.URL, "admin-role-manager", "correct horse").Token
	ordinary := login(t, s.URL, "ordinary", "correct horse").Token
	if status, body := request(t, http.MethodGet, s.URL+"/v1/control-roles", "", reader); status != http.StatusOK {
		t.Fatalf("control reader: %d %s", status, body)
	}
	for _, token := range []string{ordinary, manager, writer} {
		if status, body := request(t, http.MethodGet, s.URL+"/v1/control-roles", "", token); status != http.StatusForbidden {
			t.Fatalf("unauthorized control read: %d %s", status, body)
		}
	}
	for _, token := range []string{ordinary, manager, reader} {
		if status, body := request(t, http.MethodPost, s.URL+"/v1/control-roles", `{"id":"blocked","name":"Blocked"}`, token); status != http.StatusForbidden {
			t.Fatalf("unauthorized control write: %d %s", status, body)
		}
	}
	if status, body := request(t, http.MethodPost, s.URL+"/v1/control-roles", `{"id":"written","name":"Written"}`, writer); status != http.StatusCreated {
		t.Fatalf("control writer: %d %s", status, body)
	}
	if _, err := s.Accounts.SetDevicePolicy("managed-box", account.DevicePolicyOpen, 0, nil, nil, "root"); err != nil {
		t.Fatal(err)
	}
	controlRole, err := s.Accounts.CreateControlRole("bound-role", "Bound role", "", "", controlrole.Settings{})
	if err != nil {
		t.Fatal(err)
	}
	bindingBody := mustJSON(t, map[string]any{"username": "ordinary", "peer_id": "managed-box", "role_id": controlRole.ID, "if_role_revision": controlRole.Revision})
	status, body := request(t, http.MethodPost, s.URL+"/v1/control-role-bindings", bindingBody, writer)
	if status != http.StatusCreated {
		t.Fatalf("control writer could not manage bindings: %d %s", status, body)
	}
	var binding account.ControlRoleBinding
	if err := json.Unmarshal(body, &binding); err != nil {
		t.Fatal(err)
	}
	if status, body = request(t, http.MethodGet, s.URL+"/v1/control-role-bindings", "", reader); status != http.StatusOK {
		t.Fatalf("control reader could not list bindings: %d %s", status, body)
	}
	for _, token := range []string{writer, manager, ordinary} {
		if status, body = request(t, http.MethodGet, s.URL+"/v1/control-role-bindings", "", token); status != http.StatusForbidden {
			t.Fatalf("binding read crossed permission boundary: %d %s", status, body)
		}
	}
	if status, body = request(t, http.MethodGet, s.URL+"/v1/control-role-receipts?peer_id=managed-box", "", reader); status != http.StatusOK {
		t.Fatalf("control reader could not query receipts: %d %s", status, body)
	}
	for _, token := range []string{manager, ordinary, writer} {
		if status, body = request(t, http.MethodGet, s.URL+"/v1/control-role-receipts?peer_id=managed-box", "", token); status != http.StatusForbidden {
			t.Fatalf("receipt read crossed permission boundary: %d %s", status, body)
		}
	}
	if status, body = request(t, http.MethodDelete, s.URL+"/v1/control-role-bindings/"+binding.ID+"?if_revision="+binding.Revision, "", reader); status != http.StatusForbidden {
		t.Fatalf("control reader could unbind: %d %s", status, body)
	}
	if status, body = request(t, http.MethodDelete, s.URL+"/v1/control-role-bindings/"+binding.ID+"?if_revision="+binding.Revision, "", writer); status != http.StatusNoContent {
		t.Fatalf("control writer could not unbind: %d %s", status, body)
	}
	if status, body := request(t, http.MethodPost, s.URL+"/v1/admin-roles", `{"id":"escalation","name":"Escalation","permissions":["accounts.write"]}`, writer); status != http.StatusForbidden {
		t.Fatalf("control write granted Admin Role authority: %d %s", status, body)
	}
	devices := createToken(t, s.URL, root, `{"name":"device-admin","role":"admin","resources":["devices"],"expires_in_seconds":3600}`)
	if status, body := request(t, http.MethodGet, s.URL+"/v1/control-roles", "", devices.Secret); status != http.StatusForbidden {
		t.Fatalf("device token crossed resource boundary: %d %s", status, body)
	}
}
