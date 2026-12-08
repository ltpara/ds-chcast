package account

import (
	"crypto/sha256"
	"database/sql"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"strings"
	"time"

	"github.com/ltpara/ds-chcast/server/internal/controlrole"
	"github.com/ltpara/ds-chcast/server/internal/registry"
)

var (
	ErrUnknownControlRole          = errors.New("unknown control role")
	ErrControlRoleExists           = errors.New("control role already exists")
	ErrControlRoleRevisionRequired = errors.New("control role revision is required")
	ErrControlRoleRevisionConflict = errors.New("control role revision changed; reload before saving")
	ErrControlRoleInUse            = errors.New("control role still has child roles or bindings")
	ErrControlRoleQuota            = errors.New("control role or binding quota exceeded")
	ErrUnknownControlRoleBinding   = errors.New("unknown control role binding")
	ErrControlRoleBindingExists    = errors.New("control role binding already exists")
)

const maxControlRoleBindings = 8192

type ControlRole struct {
	controlrole.Role
	Name        string    `json:"name"`
	Description string    `json:"description,omitempty"`
	CreatedAt   time.Time `json:"created_at"`
	UpdatedAt   time.Time `json:"updated_at"`
}

type ControlRoleBinding struct {
	ID        string    `json:"id"`
	Revision  string    `json:"revision"`
	RoleID    string    `json:"role_id"`
	UserID    string    `json:"user_id"`
	Username  string    `json:"username"`
	GroupID   string    `json:"group_id,omitempty"`
	PeerID    string    `json:"peer_id"`
	CreatedAt time.Time `json:"created_at"`
}

type ControlRoleGroupBinding struct {
	ID        string    `json:"id"`
	Revision  string    `json:"revision"`
	RoleID    string    `json:"role_id"`
	GroupID   string    `json:"group_id"`
	GroupName string    `json:"group_name"`
	PeerID    string    `json:"peer_id"`
	CreatedAt time.Time `json:"created_at"`
}

const maxControlRoleGroupBindings = 8192

// ControlRoleSnapshot is scoped to an exact account/device and one database
// snapshot. Neither Digest nor Generation is a signature or host receipt.
type ControlRoleSnapshot struct {
	UserID     string               `json:"user_id"`
	PeerID     string               `json:"peer_id"`
	Generation int64                `json:"generation"`
	Bindings   []ControlRoleBinding `json:"bindings"`
	Result     controlrole.Result   `json:"result"`
	Digest     string               `json:"digest"`
	// Revision is the canonical all-capability policy context. Digest above
	// remains a preview of the caller's request and explicit limits.
	Revision string `json:"control_role_revision,omitempty"`
	// RolePermissionCeiling includes the canonical hard caps and dependent
	// capability removals, so signed metadata agrees with the host snapshot.
	RolePermissionCeiling uint32 `json:"-"`
	// Admission belongs to the same database snapshot as roles/bindings.
	// The API still checks a current registry owner override separately.
	Admission DeviceAdmission `json:"-"`
	Username  string          `json:"-"`
}

func applyControlRoles(db *sql.DB) error {
	for _, statement := range []string{
		`CREATE TABLE IF NOT EXISTS control_role_state (
			id INTEGER PRIMARY KEY CHECK(id = 1), generation BIGINT NOT NULL DEFAULT 0
		)`,
		`INSERT INTO control_role_state(id,generation) VALUES(1,0) ON CONFLICT(id) DO NOTHING`,
		`CREATE TABLE IF NOT EXISTS control_roles (
			id TEXT PRIMARY KEY, revision TEXT NOT NULL, name TEXT NOT NULL,
			description TEXT NOT NULL DEFAULT '', parent_id TEXT NOT NULL DEFAULT '',
			settings_json TEXT NOT NULL, created_at BIGINT NOT NULL, updated_at BIGINT NOT NULL
		)`,
		`CREATE INDEX IF NOT EXISTS control_roles_parent ON control_roles(parent_id)`,
		`CREATE TABLE IF NOT EXISTS control_role_bindings (
			id TEXT PRIMARY KEY, revision TEXT NOT NULL,
			role_id TEXT NOT NULL REFERENCES control_roles(id) ON DELETE RESTRICT,
			user_id TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE,
			peer_id TEXT NOT NULL, created_at BIGINT NOT NULL,
			UNIQUE(role_id,user_id,peer_id)
		)`,
		`CREATE INDEX IF NOT EXISTS control_role_bindings_subject ON control_role_bindings(user_id,peer_id)`,
	} {
		if _, err := db.Exec(statement); err != nil {
			return fmt.Errorf("create control roles: %w", err)
		}
	}
	// Keep the materialized built-in admin definition aligned with the new
	// stable management permission keys, without rewriting custom roles.
	permissions, _ := BuiltinRolePermissions(RoleAdmin)
	revision, err := newRandomHex(16)
	if err != nil {
		return err
	}
	encoded := strings.Join(permissions, ",")
	if _, err := db.Exec(`UPDATE admin_roles SET permissions=?,revision=? WHERE id=? AND builtin=1 AND permissions<>?`, encoded, revision, RoleAdmin, encoded); err != nil {
		return err
	}
	return nil
}

func applyControlRoleGroupBindings(db *sql.DB) error {
	for _, statement := range []string{
		`CREATE TABLE IF NOT EXISTS control_role_group_bindings (
			id TEXT PRIMARY KEY, revision TEXT NOT NULL,
			role_id TEXT NOT NULL REFERENCES control_roles(id) ON DELETE RESTRICT,
			group_id TEXT NOT NULL REFERENCES account_groups(id) ON DELETE CASCADE,
			peer_id TEXT NOT NULL, created_at BIGINT NOT NULL,
			UNIQUE(role_id,group_id,peer_id)
		)`,
		`CREATE INDEX IF NOT EXISTS control_role_group_bindings_scope ON control_role_group_bindings(group_id,peer_id)`,
	} {
		if _, err := db.Exec(statement); err != nil {
			return fmt.Errorf("create control role group binding schema: %w", err)
		}
	}
	return nil
}

type controlRoleQuery interface {
	Query(string, ...any) (*sql.Rows, error)
}

func readControlRoles(query controlRoleQuery) ([]ControlRole, error) {
	rows, err := query.Query(`SELECT id,revision,name,description,parent_id,settings_json,created_at,updated_at
		FROM control_roles ORDER BY id`)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	roles := []ControlRole{}
	for rows.Next() {
		var role ControlRole
		var raw string
		var created, updated int64
		if err := rows.Scan(&role.ID, &role.Revision, &role.Name, &role.Description, &role.ParentID, &raw, &created, &updated); err != nil {
			return nil, err
		}
		if err := json.Unmarshal([]byte(raw), &role.Settings); err != nil {
			return nil, fmt.Errorf("decode control role %s: %w", role.ID, err)
		}
		role.CreatedAt, role.UpdatedAt = timeFromMillis(created), timeFromMillis(updated)
		roles = append(roles, role)
		if len(roles) > controlrole.MaxRoles {
			return nil, ErrControlRoleQuota
		}
	}
	return roles, rows.Err()
}

func controlRoleGraph(roles []ControlRole) []controlrole.Role {
	graph := make([]controlrole.Role, 0, len(roles))
	for _, role := range roles {
		graph = append(graph, role.Role)
	}
	return graph
}

func validateControlRoleGraph(roles []ControlRole) error {
	_, err := controlrole.Resolve(controlRoleGraph(roles), nil, 0, controlrole.Limits{})
	return err
}

// A conditional write is the first transaction statement. It serializes graph
// and binding mutations across Store instances, including PostgreSQL servers,
// without a SQLite read-lock upgrade. Failed transactions roll it back too.
func (s *Store) beginControlRoleMutation() (*sql.Tx, error) {
	tx, err := s.db.Begin()
	if err != nil {
		return nil, err
	}
	result, err := tx.Exec(`UPDATE control_role_state SET generation=generation+1 WHERE id=1 AND generation < 9007199254740991`)
	if err == nil {
		var affected int64
		affected, err = result.RowsAffected()
		if err == nil && affected != 1 {
			err = errors.New("control role generation is missing or exhausted")
		}
	}
	if err != nil {
		tx.Rollback()
		return nil, err
	}
	return tx, nil
}

func (s *Store) ListControlRoles() ([]ControlRole, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	return readControlRoles(s.db)
}

// UserIDByUsername resolves the case-insensitive unique account name to its
// stable identity without paging or substring matching the account directory.
func (s *Store) UserIDByUsername(username string) (string, error) {
	username = strings.TrimSpace(username)
	if username == "" {
		return "", ErrUnknownUser
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	var userID string
	err := s.db.QueryRow(`SELECT id FROM users WHERE username=?`, username).Scan(&userID)
	if errors.Is(err, sql.ErrNoRows) {
		return "", ErrUnknownUser
	}
	return userID, err
}

func (s *Store) ControlRole(id string) (ControlRole, error) {
	roles, err := s.ListControlRoles()
	if err != nil {
		return ControlRole{}, err
	}
	for _, role := range roles {
		if role.ID == strings.TrimSpace(id) {
			return role, nil
		}
	}
	return ControlRole{}, ErrUnknownControlRole
}

func normalizeControlRole(id, name, description, parent string, settings controlrole.Settings) (ControlRole, error) {
	id, parent = strings.TrimSpace(id), strings.TrimSpace(parent)
	name = normalizeText(name, maxName)
	if !registry.ValidID(id) || name == "" || (parent != "" && !registry.ValidID(parent)) {
		return ControlRole{}, fmt.Errorf("%w: invalid role identity or name", controlrole.ErrInvalid)
	}
	normalized, err := controlrole.Normalize(settings)
	if err != nil {
		return ControlRole{}, err
	}
	revision, err := newRandomHex(16)
	if err != nil {
		return ControlRole{}, err
	}
	return ControlRole{Role: controlrole.Role{ID: id, Revision: revision, ParentID: parent, Settings: normalized},
		Name: name, Description: normalizeText(description, maxGroupDescription)}, nil
}

func (s *Store) CreateControlRole(id, name, description, parent string, settings controlrole.Settings) (ControlRole, error) {
	role, err := normalizeControlRole(id, name, description, parent, settings)
	if err != nil {
		return ControlRole{}, err
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	tx, err := s.beginControlRoleMutation()
	if err != nil {
		return ControlRole{}, err
	}
	defer tx.Rollback()
	roles, err := readControlRoles(tx)
	if err != nil {
		return ControlRole{}, err
	}
	for _, existing := range roles {
		if existing.ID == role.ID {
			return ControlRole{}, ErrControlRoleExists
		}
	}
	if len(roles) >= controlrole.MaxRoles {
		return ControlRole{}, ErrControlRoleQuota
	}
	if err := validateControlRoleGraph(append(roles, role)); err != nil {
		return ControlRole{}, err
	}
	now := timeFromMillis(unixMillis(s.now()))
	role.CreatedAt, role.UpdatedAt = now, now
	encoded, err := json.Marshal(role.Settings)
	if err != nil {
		return ControlRole{}, err
	}
	if _, err := tx.Exec(`INSERT INTO control_roles(id,revision,name,description,parent_id,settings_json,created_at,updated_at)
		VALUES(?,?,?,?,?,?,?,?)`, role.ID, role.Revision, role.Name, role.Description, role.ParentID, string(encoded), unixMillis(now), unixMillis(now)); err != nil {
		return ControlRole{}, err
	}
	if err := s.commitControlRoleMutation(tx); err != nil {
		return ControlRole{}, err
	}
	return role, nil
}

func (s *Store) UpdateControlRole(id, name, description, parent string, settings controlrole.Settings, ifRevision string) (ControlRole, error) {
	if ifRevision == "" {
		return ControlRole{}, ErrControlRoleRevisionRequired
	}
	role, err := normalizeControlRole(id, name, description, parent, settings)
	if err != nil {
		return ControlRole{}, err
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	tx, err := s.beginControlRoleMutation()
	if err != nil {
		return ControlRole{}, err
	}
	defer tx.Rollback()
	roles, err := readControlRoles(tx)
	if err != nil {
		return ControlRole{}, err
	}
	found := false
	for index, existing := range roles {
		if existing.ID != role.ID {
			continue
		}
		if existing.Revision != ifRevision {
			return ControlRole{}, ErrControlRoleRevisionConflict
		}
		role.CreatedAt, role.UpdatedAt = existing.CreatedAt, timeFromMillis(unixMillis(s.now()))
		roles[index] = role
		found = true
	}
	if !found {
		return ControlRole{}, ErrUnknownControlRole
	}
	if err := validateControlRoleGraph(roles); err != nil {
		return ControlRole{}, err
	}
	encoded, err := json.Marshal(role.Settings)
	if err != nil {
		return ControlRole{}, err
	}
	result, err := tx.Exec(`UPDATE control_roles SET revision=?,name=?,description=?,parent_id=?,settings_json=?,updated_at=? WHERE id=? AND revision=?`,
		role.Revision, role.Name, role.Description, role.ParentID, string(encoded), unixMillis(role.UpdatedAt), role.ID, ifRevision)
	if err != nil {
		return ControlRole{}, err
	}
	if affected, err := result.RowsAffected(); err != nil || affected != 1 {
		if err != nil {
			return ControlRole{}, err
		}
		return ControlRole{}, ErrControlRoleRevisionConflict
	}
	if err := s.commitControlRoleMutation(tx); err != nil {
		return ControlRole{}, err
	}
	return role, nil
}

func (s *Store) DeleteControlRole(id, ifRevision string) error {
	if ifRevision == "" {
		return ErrControlRoleRevisionRequired
	}
	id = strings.TrimSpace(id)
	s.mu.Lock()
	defer s.mu.Unlock()
	tx, err := s.beginControlRoleMutation()
	if err != nil {
		return err
	}
	defer tx.Rollback()
	var revision string
	if err := tx.QueryRow(`SELECT revision FROM control_roles WHERE id=?`, strings.TrimSpace(id)).Scan(&revision); err != nil {
		if errors.Is(err, sql.ErrNoRows) {
			return ErrUnknownControlRole
		}
		return err
	}
	if revision != ifRevision {
		return ErrControlRoleRevisionConflict
	}
	var dependencies int
	if err := tx.QueryRow(`SELECT (SELECT COUNT(*) FROM control_roles WHERE parent_id=?) +
		(SELECT COUNT(*) FROM control_role_bindings WHERE role_id=?) +
		(SELECT COUNT(*) FROM control_role_group_bindings WHERE role_id=?)`, id, id, id).Scan(&dependencies); err != nil {
		return err
	}
	if dependencies != 0 {
		return ErrControlRoleInUse
	}
	if _, err := tx.Exec(`DELETE FROM control_roles WHERE id=? AND revision=?`, id, ifRevision); err != nil {
		return err
	}
	return s.commitControlRoleMutation(tx)
}

func readControlRoleBindings(query controlRoleQuery, userID, peerID string) ([]ControlRoleBinding, error) {
	statement := `SELECT b.id,b.revision,b.role_id,b.user_id,u.username,b.peer_id,b.created_at
		FROM control_role_bindings b JOIN users u ON u.id=b.user_id WHERE 1=1`
	args := []any{}
	if userID != "" {
		statement += ` AND b.user_id=?`
		args = append(args, userID)
	}
	if peerID != "" {
		statement += ` AND b.peer_id=?`
		args = append(args, peerID)
	}
	statement += ` ORDER BY b.id`
	rows, err := query.Query(statement, args...)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	bindings := []ControlRoleBinding{}
	for rows.Next() {
		var binding ControlRoleBinding
		var created int64
		if err := rows.Scan(&binding.ID, &binding.Revision, &binding.RoleID, &binding.UserID, &binding.Username, &binding.PeerID, &created); err != nil {
			return nil, err
		}
		binding.CreatedAt = timeFromMillis(created)
		bindings = append(bindings, binding)
		if len(bindings) > maxControlRoleBindings {
			return nil, ErrControlRoleQuota
		}
	}
	return bindings, rows.Err()
}

func (s *Store) ControlRoleBindings(userID, peerID string) ([]ControlRoleBinding, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	return readControlRoleBindings(s.db, strings.TrimSpace(userID), strings.TrimSpace(peerID))
}

func readControlRoleGroupBindings(query controlRoleQuery, groupID, peerID string) ([]ControlRoleGroupBinding, error) {
	statement := `SELECT b.id,b.revision,b.role_id,b.group_id,g.name,b.peer_id,b.created_at
		FROM control_role_group_bindings b JOIN account_groups g ON g.id=b.group_id WHERE 1=1`
	args := []any{}
	if groupID != "" {
		statement += ` AND b.group_id=?`
		args = append(args, groupID)
	}
	if peerID != "" {
		statement += ` AND b.peer_id=?`
		args = append(args, peerID)
	}
	statement += ` ORDER BY b.id`
	rows, err := query.Query(statement, args...)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	out := make([]ControlRoleGroupBinding, 0)
	for rows.Next() {
		var binding ControlRoleGroupBinding
		var created int64
		if err := rows.Scan(&binding.ID, &binding.Revision, &binding.RoleID, &binding.GroupID, &binding.GroupName, &binding.PeerID, &created); err != nil {
			return nil, err
		}
		binding.CreatedAt = timeFromMillis(created)
		out = append(out, binding)
		if len(out) > maxControlRoleGroupBindings {
			return nil, ErrControlRoleQuota
		}
	}
	return out, rows.Err()
}

func (s *Store) ControlRoleGroupBindings(groupID, peerID string) ([]ControlRoleGroupBinding, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	return readControlRoleGroupBindings(s.db, strings.TrimSpace(groupID), strings.TrimSpace(peerID))
}

// readEffectiveControlRoleBindings expands account-group assignments to exact
// user/device subjects in the same database snapshot. GroupID remains in each
// binding proof so inherited authority records its source.
func readEffectiveControlRoleBindings(query controlRoleQuery, userID, peerID string) ([]ControlRoleBinding, error) {
	direct, err := readControlRoleBindings(query, userID, peerID)
	if err != nil {
		return nil, err
	}
	rows, err := query.Query(`SELECT b.id,b.revision,b.role_id,m.user_id,u.username,b.group_id,b.peer_id,b.created_at
		FROM control_role_group_bindings b
		JOIN account_group_members m ON m.group_id=b.group_id
		JOIN users u ON u.id=m.user_id
		WHERE (?='' OR m.user_id=?) AND (?='' OR b.peer_id=?)
		ORDER BY b.peer_id,m.user_id,b.id`, userID, userID, peerID, peerID)
	if err != nil {
		return nil, err
	}
	for rows.Next() {
		var binding ControlRoleBinding
		var created int64
		if err := rows.Scan(&binding.ID, &binding.Revision, &binding.RoleID, &binding.UserID, &binding.Username,
			&binding.GroupID, &binding.PeerID, &created); err != nil {
			rows.Close()
			return nil, err
		}
		binding.CreatedAt = timeFromMillis(created)
		direct = append(direct, binding)
		if len(direct) > maxControlRoleBindings+131072 {
			rows.Close()
			return nil, ErrControlRoleQuota
		}
	}
	if err := rows.Err(); err != nil {
		rows.Close()
		return nil, err
	}
	rows.Close()
	return direct, nil
}

func uniqueControlRoleIDs(bindings []ControlRoleBinding) []string {
	seen := make(map[string]bool, len(bindings))
	ids := make([]string, 0, len(bindings))
	for _, binding := range bindings {
		if !seen[binding.RoleID] {
			seen[binding.RoleID] = true
			ids = append(ids, binding.RoleID)
		}
	}
	return ids
}

// BindControlRole binds on behalf of a direct Store caller; the audit record
// names the actor "system". Console paths use BindControlRoleBy.
func (s *Store) BindControlRole(roleID, userID, peerID, ifRoleRevision string) (ControlRoleBinding, error) {
	return s.BindControlRoleBy("system", roleID, userID, peerID, ifRoleRevision)
}

// BindControlRoleBy requires the role incarnation checked by the caller. The
// binding has its own revision so a stale unbind cannot remove a replacement.
// A binding permanently adds the subject to the host's complete role policy
// (its tombstone must outlive the binding), so the target must already be a
// centrally managed device; an arbitrary valid id is refused.
func (s *Store) BindControlRoleBy(actor, roleID, userID, peerID, ifRoleRevision string) (ControlRoleBinding, error) {
	if ifRoleRevision == "" {
		return ControlRoleBinding{}, ErrControlRoleRevisionRequired
	}
	roleID, userID, peerID = strings.TrimSpace(roleID), strings.TrimSpace(userID), strings.TrimSpace(peerID)
	if !registry.ValidID(roleID) || userID == "" || !registry.ValidID(peerID) {
		return ControlRoleBinding{}, fmt.Errorf("%w: binding identity", controlrole.ErrInvalid)
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	tx, err := s.beginControlRoleMutation()
	if err != nil {
		return ControlRoleBinding{}, err
	}
	defer tx.Rollback()
	var roleRevision string
	if err := tx.QueryRow(`SELECT revision FROM control_roles WHERE id=?`, roleID).Scan(&roleRevision); err != nil {
		if errors.Is(err, sql.ErrNoRows) {
			return ControlRoleBinding{}, ErrUnknownControlRole
		}
		return ControlRoleBinding{}, err
	}
	if roleRevision != ifRoleRevision {
		return ControlRoleBinding{}, ErrControlRoleRevisionConflict
	}
	var username string
	if err := tx.QueryRow(`SELECT username FROM users WHERE id=?`, userID).Scan(&username); err != nil {
		if errors.Is(err, sql.ErrNoRows) {
			return ControlRoleBinding{}, ErrUnknownUser
		}
		return ControlRoleBinding{}, err
	}
	var managed int
	if err := tx.QueryRow(`SELECT COUNT(*) FROM device_policies WHERE peer_id=?`, peerID).Scan(&managed); err != nil {
		return ControlRoleBinding{}, err
	}
	if managed == 0 {
		return ControlRoleBinding{}, fmt.Errorf("%w: %s", ErrControlRoleDeviceUnmanaged, peerID)
	}
	var count int
	if err := tx.QueryRow(`SELECT COUNT(*) FROM control_role_bindings WHERE role_id=? AND user_id=? AND peer_id=?`, roleID, userID, peerID).Scan(&count); err != nil {
		return ControlRoleBinding{}, err
	}
	if count != 0 {
		return ControlRoleBinding{}, ErrControlRoleBindingExists
	}
	if err := tx.QueryRow(`SELECT COUNT(*) FROM control_role_bindings WHERE user_id=? AND peer_id=?`, userID, peerID).Scan(&count); err != nil {
		return ControlRoleBinding{}, err
	}
	if count >= controlrole.MaxBindings {
		return ControlRoleBinding{}, ErrControlRoleQuota
	}
	if err := tx.QueryRow(`SELECT COUNT(*) FROM control_role_bindings`).Scan(&count); err != nil {
		return ControlRoleBinding{}, err
	}
	if count >= maxControlRoleBindings {
		return ControlRoleBinding{}, ErrControlRoleQuota
	}
	id, err := newRandomHex(16)
	if err != nil {
		return ControlRoleBinding{}, err
	}
	revision, err := newRandomHex(16)
	if err != nil {
		return ControlRoleBinding{}, err
	}
	binding := ControlRoleBinding{ID: id, Revision: revision, RoleID: roleID, UserID: userID, Username: username, PeerID: peerID, CreatedAt: timeFromMillis(unixMillis(s.now()))}
	if err := rememberControlRoleSubjectTx(tx, userID, peerID); err != nil {
		return ControlRoleBinding{}, err
	}
	if _, err := tx.Exec(`INSERT INTO control_role_bindings(id,revision,role_id,user_id,peer_id,created_at) VALUES(?,?,?,?,?,?)`,
		binding.ID, binding.Revision, binding.RoleID, binding.UserID, binding.PeerID, unixMillis(binding.CreatedAt)); err != nil {
		return ControlRoleBinding{}, err
	}
	// The success record commits atomically with the binding and its policy.
	if _, err := s.appendAuditTx(tx, AuditEvent{Username: actor, Action: AuditControlRoleBind, HostID: peerID, Success: true,
		Detail: fmt.Sprintf("bound control role %s (revision %s) to %s (%s) on %s as binding %s revision %s",
			roleID, roleRevision, username, userID, peerID, binding.ID, binding.Revision)}); err != nil {
		return ControlRoleBinding{}, err
	}
	if err := s.commitControlRoleMutation(tx); err != nil {
		return ControlRoleBinding{}, err
	}
	return binding, nil
}

// UnbindControlRole unbinds on behalf of a direct Store caller ("system").
func (s *Store) UnbindControlRole(id, ifRevision string) error {
	return s.UnbindControlRoleBy("system", id, ifRevision)
}

// UnbindControlRoleBy removes one exact binding incarnation. The subject's
// history stays, so the host keeps receiving its tombstone.
func (s *Store) UnbindControlRoleBy(actor, id, ifRevision string) error {
	if ifRevision == "" {
		return ErrControlRoleRevisionRequired
	}
	id = strings.TrimSpace(id)
	s.mu.Lock()
	defer s.mu.Unlock()
	tx, err := s.beginControlRoleMutation()
	if err != nil {
		return err
	}
	defer tx.Rollback()
	var revision, roleID, userID, peerID string
	if err := tx.QueryRow(`SELECT revision,role_id,user_id,peer_id FROM control_role_bindings WHERE id=?`, strings.TrimSpace(id)).Scan(&revision, &roleID, &userID, &peerID); err != nil {
		if errors.Is(err, sql.ErrNoRows) {
			return ErrUnknownControlRoleBinding
		}
		return err
	}
	if revision != ifRevision {
		return ErrControlRoleRevisionConflict
	}
	if err := rememberControlRoleSubjectTx(tx, userID, peerID); err != nil {
		return err
	}
	if _, err := tx.Exec(`DELETE FROM control_role_bindings WHERE id=? AND revision=?`, id, ifRevision); err != nil {
		return err
	}
	if _, err := s.appendAuditTx(tx, AuditEvent{Username: actor, Action: AuditControlRoleUnbind, HostID: peerID, Success: true,
		Detail: fmt.Sprintf("unbound control role %s from %s on %s (binding %s revision %s)", roleID, userID, peerID, id, revision)}); err != nil {
		return err
	}
	return s.commitControlRoleMutation(tx)
}

// BindControlRoleGroupBy applies one role to every current and future member
// of an account group on one managed device. Current members get durable
// subject history in the same transaction; AddGroupMember extends that history
// before committing a later membership change.
func (s *Store) BindControlRoleGroupBy(actor, roleID, groupID, peerID, ifRoleRevision string) (ControlRoleGroupBinding, error) {
	if ifRoleRevision == "" {
		return ControlRoleGroupBinding{}, ErrControlRoleRevisionRequired
	}
	roleID, groupID, peerID = strings.TrimSpace(roleID), strings.TrimSpace(groupID), strings.TrimSpace(peerID)
	if !registry.ValidID(roleID) || !registry.ValidID(groupID) || !registry.ValidID(peerID) {
		return ControlRoleGroupBinding{}, fmt.Errorf("%w: group binding identity", controlrole.ErrInvalid)
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	tx, err := s.beginControlRoleMutation()
	if err != nil {
		return ControlRoleGroupBinding{}, err
	}
	defer tx.Rollback()
	var roleRevision, groupName string
	if err := tx.QueryRow(`SELECT revision FROM control_roles WHERE id=?`, roleID).Scan(&roleRevision); err != nil {
		if errors.Is(err, sql.ErrNoRows) {
			return ControlRoleGroupBinding{}, ErrUnknownControlRole
		}
		return ControlRoleGroupBinding{}, err
	}
	if roleRevision != ifRoleRevision {
		return ControlRoleGroupBinding{}, ErrControlRoleRevisionConflict
	}
	if err := tx.QueryRow(`SELECT name FROM account_groups WHERE id=?`, groupID).Scan(&groupName); err != nil {
		if errors.Is(err, sql.ErrNoRows) {
			return ControlRoleGroupBinding{}, ErrUnknownAccountGroup
		}
		return ControlRoleGroupBinding{}, err
	}
	var managed int
	if err := tx.QueryRow(`SELECT COUNT(*) FROM device_policies WHERE peer_id=?`, peerID).Scan(&managed); err != nil {
		return ControlRoleGroupBinding{}, err
	}
	if managed == 0 {
		return ControlRoleGroupBinding{}, fmt.Errorf("%w: %s", ErrControlRoleDeviceUnmanaged, peerID)
	}
	var count int
	if err := tx.QueryRow(`SELECT COUNT(*) FROM control_role_group_bindings WHERE role_id=? AND group_id=? AND peer_id=?`, roleID, groupID, peerID).Scan(&count); err != nil {
		return ControlRoleGroupBinding{}, err
	}
	if count != 0 {
		return ControlRoleGroupBinding{}, ErrControlRoleBindingExists
	}
	if err := tx.QueryRow(`SELECT COUNT(*) FROM control_role_group_bindings`).Scan(&count); err != nil {
		return ControlRoleGroupBinding{}, err
	}
	if count >= maxControlRoleGroupBindings {
		return ControlRoleGroupBinding{}, ErrControlRoleQuota
	}
	id, err := newRandomHex(16)
	if err != nil {
		return ControlRoleGroupBinding{}, err
	}
	revision, err := newRandomHex(16)
	if err != nil {
		return ControlRoleGroupBinding{}, err
	}
	binding := ControlRoleGroupBinding{ID: id, Revision: revision, RoleID: roleID, GroupID: groupID,
		GroupName: groupName, PeerID: peerID, CreatedAt: timeFromMillis(unixMillis(s.now()))}
	if _, err := tx.Exec(`INSERT INTO control_role_group_bindings(id,revision,role_id,group_id,peer_id,created_at) VALUES(?,?,?,?,?,?)`,
		binding.ID, binding.Revision, binding.RoleID, binding.GroupID, binding.PeerID, unixMillis(binding.CreatedAt)); err != nil {
		return ControlRoleGroupBinding{}, err
	}
	rows, err := tx.Query(`SELECT user_id FROM account_group_members WHERE group_id=? ORDER BY user_id`, groupID)
	if err != nil {
		return ControlRoleGroupBinding{}, err
	}
	users := []string{}
	for rows.Next() {
		var userID string
		if err := rows.Scan(&userID); err != nil {
			rows.Close()
			return ControlRoleGroupBinding{}, err
		}
		users = append(users, userID)
	}
	if err := rows.Err(); err != nil {
		rows.Close()
		return ControlRoleGroupBinding{}, err
	}
	rows.Close()
	for _, userID := range users {
		if err := rememberControlRoleSubjectTx(tx, userID, peerID); err != nil {
			return ControlRoleGroupBinding{}, err
		}
	}
	if _, err := s.appendAuditTx(tx, AuditEvent{Username: actor, Action: AuditControlRoleBind, HostID: peerID, Success: true,
		Detail: fmt.Sprintf("bound control role %s (revision %s) to account group %s (%s) on %s as binding %s revision %s",
			roleID, roleRevision, groupID, groupName, peerID, binding.ID, binding.Revision)}); err != nil {
		return ControlRoleGroupBinding{}, err
	}
	if err := s.commitControlRoleMutation(tx); err != nil {
		return ControlRoleGroupBinding{}, err
	}
	return binding, nil
}

func (s *Store) UnbindControlRoleGroupBy(actor, id, ifRevision string) error {
	if ifRevision == "" {
		return ErrControlRoleRevisionRequired
	}
	id = strings.TrimSpace(id)
	s.mu.Lock()
	defer s.mu.Unlock()
	tx, err := s.beginControlRoleMutation()
	if err != nil {
		return err
	}
	defer tx.Rollback()
	var revision, roleID, groupID, peerID string
	if err := tx.QueryRow(`SELECT revision,role_id,group_id,peer_id FROM control_role_group_bindings WHERE id=?`, id).
		Scan(&revision, &roleID, &groupID, &peerID); err != nil {
		if errors.Is(err, sql.ErrNoRows) {
			return ErrUnknownControlRoleBinding
		}
		return err
	}
	if revision != ifRevision {
		return ErrControlRoleRevisionConflict
	}
	rows, err := tx.Query(`SELECT user_id FROM account_group_members WHERE group_id=? ORDER BY user_id`, groupID)
	if err != nil {
		return err
	}
	users := []string{}
	for rows.Next() {
		var userID string
		if err := rows.Scan(&userID); err != nil {
			rows.Close()
			return err
		}
		users = append(users, userID)
	}
	if err := rows.Err(); err != nil {
		rows.Close()
		return err
	}
	rows.Close()
	for _, userID := range users {
		if err := rememberControlRoleSubjectTx(tx, userID, peerID); err != nil {
			return err
		}
	}
	if _, err := tx.Exec(`DELETE FROM control_role_group_bindings WHERE id=? AND revision=?`, id, ifRevision); err != nil {
		return err
	}
	if _, err := s.appendAuditTx(tx, AuditEvent{Username: actor, Action: AuditControlRoleUnbind, HostID: peerID, Success: true,
		Detail: fmt.Sprintf("unbound control role %s from account group %s on %s (binding %s revision %s)", roleID, groupID, peerID, id, revision)}); err != nil {
		return err
	}
	return s.commitControlRoleMutation(tx)
}

// ResolveControlRoles reads generation, roles, subject and bindings from one
// repeatable-read snapshot. The scoped digest prevents identical role graphs
// from being cached across accounts/devices or binding incarnations.
func (s *Store) ResolveControlRoles(userID, peerID string, requested uint32, limits controlrole.Limits) (ControlRoleSnapshot, error) {
	userID, peerID = strings.TrimSpace(userID), strings.TrimSpace(peerID)
	if userID == "" || !registry.ValidID(peerID) {
		return ControlRoleSnapshot{}, fmt.Errorf("%w: snapshot identity", controlrole.ErrInvalid)
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	tx, err := s.db.Begin()
	if err != nil {
		return ControlRoleSnapshot{}, err
	}
	defer tx.Rollback()
	if s.dialect == dialectPostgres {
		// The metric driver's legacy Begin interface does not expose
		// ConnBeginTx options. Set isolation before the first snapshot read;
		// SQLite's read transaction already retains its initial snapshot.
		if _, err := tx.Exec(`SET TRANSACTION ISOLATION LEVEL REPEATABLE READ READ ONLY`); err != nil {
			return ControlRoleSnapshot{}, err
		}
	}
	snapshot := ControlRoleSnapshot{UserID: userID, PeerID: peerID}
	if err := controlRoleRecoveryError(tx, peerID); err != nil {
		return ControlRoleSnapshot{}, err
	}
	if err := tx.QueryRow(`SELECT generation FROM control_role_state WHERE id=1`).Scan(&snapshot.Generation); err != nil {
		return ControlRoleSnapshot{}, err
	}
	var banned bool
	if err := tx.QueryRow(`SELECT banned,username FROM users WHERE id=?`, userID).Scan(&banned, &snapshot.Username); err != nil {
		if errors.Is(err, sql.ErrNoRows) {
			return ControlRoleSnapshot{}, ErrUnknownUser
		}
		return ControlRoleSnapshot{}, err
	}
	if banned {
		return ControlRoleSnapshot{}, ErrAccountBanned
	}
	snapshot.Admission, err = s.checkDeviceAdmission(tx, peerID, userID)
	if err != nil {
		return ControlRoleSnapshot{}, err
	}
	roles, err := readControlRoles(tx)
	if err != nil {
		return ControlRoleSnapshot{}, err
	}
	snapshot.Bindings, err = readEffectiveControlRoleBindings(tx, userID, peerID)
	if err != nil {
		return ControlRoleSnapshot{}, err
	}
	bound := uniqueControlRoleIDs(snapshot.Bindings)
	snapshot.Result, err = controlrole.Resolve(controlRoleGraph(roles), bound, requested, limits)
	if err != nil {
		return ControlRoleSnapshot{}, err
	}
	// Generation is the global writer/snapshot sequence, not a subject's
	// authorization revision. Unrelated role edits must not invalidate this
	// subject's role identity or eventually disconnect its live sessions.
	encoded, err := json.Marshal(struct {
		Domain, UserID, PeerID string
		Bindings               []ControlRoleBinding
		Result                 controlrole.Result
	}{"chast-control-role-subject-v1", userID, peerID, snapshot.Bindings, snapshot.Result})
	if err != nil {
		return ControlRoleSnapshot{}, err
	}
	digest := sha256.Sum256(encoded)
	snapshot.Digest = hex.EncodeToString(digest[:])
	var epoch string
	err = tx.QueryRow(`SELECT revision FROM control_role_subjects WHERE user_id=? AND peer_id=?`, userID, peerID).Scan(&epoch)
	if err != nil && !errors.Is(err, sql.ErrNoRows) {
		return ControlRoleSnapshot{}, err
	}
	if errors.Is(err, sql.ErrNoRows) && len(snapshot.Bindings) != 0 {
		return ControlRoleSnapshot{}, errors.New("bound control role subject has no durable history")
	}
	if err == nil {
		scope, err := controlRolePolicyScope(userID, peerID, epoch, snapshot.Bindings, roles, snapshot.Admission, false, false)
		if err != nil {
			return ControlRoleSnapshot{}, err
		}
		snapshot.Revision = scope.Revision
		snapshot.RolePermissionCeiling = scope.PermissionCeiling
	}
	if err := tx.Commit(); err != nil {
		return ControlRoleSnapshot{}, err
	}
	return snapshot, nil
}
