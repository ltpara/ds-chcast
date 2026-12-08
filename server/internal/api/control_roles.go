package api

import (
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net/http"
	"sort"
	"strings"

	"github.com/ltpara/ds-chcast/server/internal/account"
	"github.com/ltpara/ds-chcast/server/internal/controlrole"
)

type controlRoleRequest struct {
	ID          string               `json:"id"`
	Name        string               `json:"name"`
	Description string               `json:"description"`
	ParentID    string               `json:"parent_id"`
	Settings    controlrole.Settings `json:"settings"`
	IfRevision  string               `json:"if_revision"`
}

type controlRoleBindingRequest struct {
	RoleID         string `json:"role_id"`
	UserID         string `json:"user_id"`
	Username       string `json:"username"`
	PeerID         string `json:"peer_id"`
	IfRoleRevision string `json:"if_role_revision"`
}

type controlRoleGroupBindingRequest struct {
	RoleID         string `json:"role_id"`
	GroupID        string `json:"group_id"`
	PeerID         string `json:"peer_id"`
	IfRoleRevision string `json:"if_role_revision"`
}

func (request *controlRoleRequest) UnmarshalJSON(data []byte) error {
	if len(data) > controlrole.MaxBytes {
		return fmt.Errorf("%w: request too large", controlrole.ErrInvalid)
	}
	decoder := json.NewDecoder(bytes.NewReader(data))
	token, err := decoder.Token()
	if err != nil || token != json.Delim('{') {
		return fmt.Errorf("%w: request must be an object", controlrole.ErrInvalid)
	}
	seen := map[string]bool{}
	parsed := controlRoleRequest{}
	for decoder.More() {
		token, err := decoder.Token()
		if err != nil {
			return err
		}
		key, ok := token.(string)
		if !ok || seen[key] {
			return fmt.Errorf("%w: duplicate request field", controlrole.ErrInvalid)
		}
		seen[key] = true
		switch key {
		case "id":
			err = decoder.Decode(&parsed.ID)
		case "name":
			err = decoder.Decode(&parsed.Name)
		case "description":
			err = decoder.Decode(&parsed.Description)
		case "parent_id":
			err = decoder.Decode(&parsed.ParentID)
		case "settings":
			err = decoder.Decode(&parsed.Settings)
		case "if_revision":
			err = decoder.Decode(&parsed.IfRevision)
		default:
			return fmt.Errorf("%w: unknown request field %s", controlrole.ErrInvalid, key)
		}
		if err != nil {
			return err
		}
	}
	if _, err := decoder.Token(); err != nil {
		return err
	}
	var trailing any
	if err := decoder.Decode(&trailing); err != io.EOF {
		return fmt.Errorf("%w: trailing JSON", controlrole.ErrInvalid)
	}
	*request = parsed
	return nil
}

func (s *server) listControlRoles(w http.ResponseWriter, r *http.Request) {
	if _, ok := s.rolePrincipal(w, r, account.PermissionControlRolesRead); !ok {
		return
	}
	roles, err := s.cfg.Accounts.ListControlRoles()
	if err != nil {
		s.writeControlRoleError(w, err)
		return
	}
	writeJSON(w, http.StatusOK, map[string]any{"roles": roles, "capabilities": controlrole.Catalog()})
}

func (s *server) getControlRole(w http.ResponseWriter, r *http.Request) {
	if _, ok := s.rolePrincipal(w, r, account.PermissionControlRolesRead); !ok {
		return
	}
	role, err := s.cfg.Accounts.ControlRole(r.PathValue("id"))
	if err != nil {
		s.writeControlRoleError(w, err)
		return
	}
	writeJSON(w, http.StatusOK, role)
}

func (s *server) createControlRole(w http.ResponseWriter, r *http.Request) {
	principal, ok := s.rolePrincipal(w, r, account.PermissionControlRolesWrite)
	if !ok {
		return
	}
	var request controlRoleRequest
	if err := decodeBody(w, r, &request); err != nil {
		writeError(w, http.StatusBadRequest, err.Error())
		return
	}
	role, err := s.cfg.Accounts.CreateControlRole(request.ID, request.Name, request.Description, request.ParentID, request.Settings)
	if err != nil {
		s.writeControlRoleError(w, err)
		return
	}
	// Affected hosts' long polls are woken by the store's commit listener.
	s.recordAudit(r, principal.Actor, account.AuditControlRoleCreate, controlRoleAuditDetail("created", role, nil), true)
	writeJSON(w, http.StatusCreated, role)
}

// maxControlRoleAuditDetail bounds the audit text; settings are at most one
// entry per catalog key, so ordinary definitions fit without truncation.
const maxControlRoleAuditDetail = 1024

// controlRoleAuditDetail records what a definition now grants or removes, not
// only its ID. With the previous definition it also names each change.
func controlRoleAuditDetail(verb string, role account.ControlRole, previous *account.ControlRole) string {
	var b strings.Builder
	fmt.Fprintf(&b, "%s control role %s revision %s", verb, role.ID, role.Revision)
	if previous != nil {
		fmt.Fprintf(&b, " (from %s)", previous.Revision)
	}
	fmt.Fprintf(&b, " name=%q parent=%q settings={%s}", role.Name, role.ParentID, controlRoleSettingsText(role.Settings))
	if previous != nil {
		changes := []string{}
		if previous.Name != role.Name {
			changes = append(changes, fmt.Sprintf("name %q->%q", previous.Name, role.Name))
		}
		if previous.ParentID != role.ParentID {
			changes = append(changes, fmt.Sprintf("parent %q->%q", previous.ParentID, role.ParentID))
		}
		keys := map[string]bool{}
		for key := range previous.Settings {
			keys[key] = true
		}
		for key := range role.Settings {
			keys[key] = true
		}
		sorted := make([]string, 0, len(keys))
		for key := range keys {
			sorted = append(sorted, key)
		}
		sort.Strings(sorted)
		for _, key := range sorted {
			before, after := controlRoleSettingState(previous.Settings, key), controlRoleSettingState(role.Settings, key)
			if before != after {
				changes = append(changes, fmt.Sprintf("%s %s->%s", key, before, after))
			}
		}
		if len(changes) == 0 {
			changes = append(changes, "description only")
		}
		fmt.Fprintf(&b, " changed: %s", strings.Join(changes, ", "))
	}
	detail := b.String()
	if len(detail) > maxControlRoleAuditDetail {
		detail = detail[:maxControlRoleAuditDetail-len(" [truncated]")] + " [truncated]"
	}
	return detail
}

func controlRoleSettingState(settings controlrole.Settings, key string) controlrole.State {
	if state, ok := settings[key]; ok && state != "" {
		return state
	}
	return controlrole.Inherit
}

func controlRoleSettingsText(settings controlrole.Settings) string {
	keys := make([]string, 0, len(settings))
	for key := range settings {
		keys = append(keys, key)
	}
	sort.Strings(keys)
	parts := make([]string, 0, len(keys))
	for _, key := range keys {
		parts = append(parts, key+"="+string(settings[key]))
	}
	return strings.Join(parts, ",")
}

func (s *server) updateControlRole(w http.ResponseWriter, r *http.Request) {
	principal, ok := s.rolePrincipal(w, r, account.PermissionControlRolesWrite)
	if !ok {
		return
	}
	var request controlRoleRequest
	if err := decodeBody(w, r, &request); err != nil {
		writeError(w, http.StatusBadRequest, err.Error())
		return
	}
	if request.ID != "" && request.ID != r.PathValue("id") {
		writeError(w, http.StatusBadRequest, "control role id does not match the request path")
		return
	}
	// The CAS below only succeeds against if_revision, so a definition read
	// now with that revision is exactly the one replaced; otherwise the audit
	// records the new state without a diff.
	var previous *account.ControlRole
	if before, err := s.cfg.Accounts.ControlRole(r.PathValue("id")); err == nil && before.Revision == request.IfRevision {
		previous = &before
	}
	role, err := s.cfg.Accounts.UpdateControlRole(r.PathValue("id"), request.Name, request.Description, request.ParentID, request.Settings, request.IfRevision)
	if err != nil {
		s.writeControlRoleError(w, err)
		return
	}
	s.recordAudit(r, principal.Actor, account.AuditControlRoleUpdate, controlRoleAuditDetail("updated", role, previous), true)
	writeJSON(w, http.StatusOK, role)
}

func (s *server) deleteControlRole(w http.ResponseWriter, r *http.Request) {
	principal, ok := s.rolePrincipal(w, r, account.PermissionControlRolesWrite)
	if !ok {
		return
	}
	id := r.PathValue("id")
	if err := s.cfg.Accounts.DeleteControlRole(id, r.URL.Query().Get("if_revision")); err != nil {
		s.writeControlRoleError(w, err)
		return
	}
	s.recordAudit(r, principal.Actor, account.AuditControlRoleDelete, "deleted control role "+id+" revision "+r.URL.Query().Get("if_revision"), true)
	w.WriteHeader(http.StatusNoContent)
}

func (s *server) listControlRoleBindings(w http.ResponseWriter, r *http.Request) {
	if _, ok := s.rolePrincipal(w, r, account.PermissionControlRolesRead); !ok {
		return
	}
	bindings, err := s.cfg.Accounts.ControlRoleBindings(r.URL.Query().Get("user_id"), r.URL.Query().Get("peer_id"))
	if err != nil {
		s.writeControlRoleError(w, err)
		return
	}
	w.Header().Set("Cache-Control", "no-store")
	writeJSON(w, http.StatusOK, map[string]any{"bindings": bindings})
}

func (s *server) createControlRoleBinding(w http.ResponseWriter, r *http.Request) {
	principal, ok := s.rolePrincipal(w, r, account.PermissionControlRolesWrite)
	if !ok {
		return
	}
	var request controlRoleBindingRequest
	if err := decodeBody(w, r, &request); err != nil {
		writeError(w, http.StatusBadRequest, err.Error())
		return
	}
	userID, username := strings.TrimSpace(request.UserID), strings.TrimSpace(request.Username)
	if userID != "" && username != "" {
		writeError(w, http.StatusBadRequest, "provide user_id or username, not both")
		return
	}
	if userID == "" && username != "" {
		var err error
		userID, err = s.cfg.Accounts.UserIDByUsername(username)
		if err != nil {
			s.writeControlRoleError(w, err)
			return
		}
	}
	binding, err := s.cfg.Accounts.BindControlRoleBy(principal.Actor, request.RoleID, userID, request.PeerID, request.IfRoleRevision)
	if err != nil {
		s.writeControlRoleError(w, err)
		return
	}
	writeJSON(w, http.StatusCreated, binding)
}

func (s *server) deleteControlRoleBinding(w http.ResponseWriter, r *http.Request) {
	principal, ok := s.rolePrincipal(w, r, account.PermissionControlRolesWrite)
	if !ok {
		return
	}
	ifRevision := r.URL.Query().Get("if_revision")
	if err := s.cfg.Accounts.UnbindControlRoleBy(principal.Actor, r.PathValue("id"), ifRevision); err != nil {
		s.writeControlRoleError(w, err)
		return
	}
	w.WriteHeader(http.StatusNoContent)
}

func (s *server) listControlRoleGroupBindings(w http.ResponseWriter, r *http.Request) {
	if _, ok := s.rolePrincipal(w, r, account.PermissionControlRolesRead); !ok {
		return
	}
	bindings, err := s.cfg.Accounts.ControlRoleGroupBindings(r.URL.Query().Get("group_id"), r.URL.Query().Get("peer_id"))
	if err != nil {
		s.writeControlRoleError(w, err)
		return
	}
	w.Header().Set("Cache-Control", "no-store")
	writeJSON(w, http.StatusOK, map[string]any{"bindings": bindings})
}

func (s *server) createControlRoleGroupBinding(w http.ResponseWriter, r *http.Request) {
	principal, ok := s.rolePrincipal(w, r, account.PermissionControlRolesWrite)
	if !ok {
		return
	}
	var request controlRoleGroupBindingRequest
	if err := decodeBody(w, r, &request); err != nil {
		writeError(w, http.StatusBadRequest, err.Error())
		return
	}
	binding, err := s.cfg.Accounts.BindControlRoleGroupBy(principal.Actor, request.RoleID, request.GroupID, request.PeerID, request.IfRoleRevision)
	if err != nil {
		s.writeControlRoleError(w, err)
		return
	}
	writeJSON(w, http.StatusCreated, binding)
}

func (s *server) deleteControlRoleGroupBinding(w http.ResponseWriter, r *http.Request) {
	principal, ok := s.rolePrincipal(w, r, account.PermissionControlRolesWrite)
	if !ok {
		return
	}
	if err := s.cfg.Accounts.UnbindControlRoleGroupBy(principal.Actor, r.PathValue("id"), r.URL.Query().Get("if_revision")); err != nil {
		s.writeControlRoleError(w, err)
		return
	}
	w.WriteHeader(http.StatusNoContent)
}

func (s *server) writeControlRoleError(w http.ResponseWriter, err error) {
	switch {
	case errors.Is(err, account.ErrUnknownControlRole), errors.Is(err, account.ErrUnknownControlRoleBinding), errors.Is(err, account.ErrUnknownUser), errors.Is(err, account.ErrUnknownAccountGroup):
		writeError(w, http.StatusNotFound, err.Error())
	case errors.Is(err, account.ErrControlRoleRevisionRequired), errors.Is(err, account.ErrInvalidAccountGroupID), errors.Is(err, controlrole.ErrInvalid):
		writeError(w, http.StatusBadRequest, err.Error())
	case errors.Is(err, account.ErrControlRoleRevisionConflict), errors.Is(err, account.ErrControlRoleExists), errors.Is(err, account.ErrControlRoleBindingExists), errors.Is(err, account.ErrControlRoleInUse), errors.Is(err, account.ErrControlRoleReceiptConflict):
		writeError(w, http.StatusConflict, err.Error())
	case errors.Is(err, account.ErrControlRoleQuota), errors.Is(err, account.ErrControlRoleDeviceUnmanaged):
		writeError(w, http.StatusConflict, err.Error())
	default:
		s.cfg.Logger.Error("control role operation failed", "error", err)
		writeError(w, http.StatusInternalServerError, "could not access control roles")
	}
}
