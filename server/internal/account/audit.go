package account

import (
	"database/sql"
	"fmt"
	"strings"
	"time"

	"github.com/ltpara/ds-chcast/server/internal/registry"
)

// AuditLogin is recorded for every login attempt, including attempts for
// unknown usernames and lockouts. The other actions cover account changes.
const (
	AuditLogin             = "login"
	AuditLogout            = "logout"
	AuditRefresh           = "session_refresh"
	AuditPasswordChange    = "password_change"
	AuditTwoFactorEnable   = "2fa_enable"
	AuditTwoFactorDisable  = "2fa_disable"
	AuditTwoFactorReset    = "2fa_reset"
	AuditTwoFactorRecovery = "2fa_recovery"
	AuditSessionRevoke     = "session_revoke"
	AuditSessionRename     = "session_rename"
	AuditLoginUnlock       = "login_unlock"
	AuditRoleChange        = "role_change"
	AuditAccountCreate     = "account_create"
	AuditAccountInvite     = "account_invite"
	AuditAccountDelete     = "account_delete"
	AuditAccountPassword   = "account_password_reset"
	AuditAccountBan        = "account_ban"
	AuditAccountUnban      = "account_unban"
	AuditAccountEmail      = "account_email"
	AuditAccountPhone      = "account_phone"
	AuditAccountSessionCap = "account_session_cap"
	AuditAccountRecover    = "account_recover"
	AuditWebAuthnRegister  = "webauthn_register"
	AuditWebAuthnRemove    = "webauthn_remove"
	AuditLoginDevicePolicy = "login_device_policy"
	AuditLoginDeviceTrust  = "login_device_trust"
	AuditLoginDeviceRevoke = "login_device_revoke"
	AuditDeviceLabels      = "device_labels"
	AuditDeviceReset       = "device_reset"
	AuditDeviceDisable     = "device_disable"
	AuditDeviceEnable      = "device_enable"
	AuditDeviceOwner       = "device_owner"
	AuditDeviceLeaseRemove = "device_lease_remove"
	AuditDeviceWake        = "device_wake"
	AuditRecordingUpload   = "recording_upload"
	AuditRecordingDelete   = "recording_delete"
	// AuditHostDenied is a Hello the host policy refused. The username is
	// unknown ("-"), the client IP is the refused address and the detail names
	// the host and refusal.
	AuditHostDenied = "host_denied"

	// AuditAccessTicket records one successful short-lived ticket issuance.
	AuditAccessTicket = "access_ticket"
	// AuditEmergencyAccess records an explicit management override. The actor
	// and the stated reason are part of the detail so the grant is never
	// indistinguishable from ordinary admission.
	AuditEmergencyAccess = "emergency_access"

	AuditGroupCreate       = "group_create"
	AuditGroupUpdate       = "group_update"
	AuditGroupDelete       = "group_delete"
	AuditGroupMemberAdd    = "group_member_add"
	AuditGroupMemberUpdate = "group_member_update"
	AuditGroupMemberRemove = "group_member_remove"
	AuditGroupDeviceAdd    = "group_device_add"
	AuditGroupDeviceRemove = "group_device_remove"

	AuditRoleCreate         = "role_create"
	AuditRoleUpdate         = "role_update"
	AuditRoleDelete         = "role_delete"
	AuditRoleBind           = "role_bind"
	AuditRoleUnbind         = "role_unbind"
	AuditControlRoleCreate  = "control_role_create"
	AuditControlRoleUpdate  = "control_role_update"
	AuditControlRoleDelete  = "control_role_delete"
	AuditControlRoleBind    = "control_role_bind"
	AuditControlRoleUnbind  = "control_role_unbind"
	AuditControlRoleReceipt = "control_role_receipt"
	// AuditControlRolePolicyDeferred records a committed narrowing security
	// action whose host role-policy refresh failed and is retried later.
	AuditControlRolePolicyDeferred = "control_role_policy_deferred"
	// AuditControlRolePolicyUnavailable records a host registration answered
	// with its base policy but without the signed role snapshot (no issuer,
	// retired key or unreadable row). It is rate limited per host.
	AuditControlRolePolicyUnavailable = "control_role_policy_unavailable"
	// A verified host cursor proved that persisted authorization regressed.
	AuditControlRoleRecoveryRequired = "control_role_recovery_required"

	AuditDevicePolicyUpdate  = "device_policy_update"
	AuditDevicePolicyDelete  = "device_policy_delete"
	AuditDevicePolicyReceipt = "device_policy_receipt"

	// Address-book target revocations are split by target kind so operators
	// can filter account-group and everyone withdrawals independently. Details
	// identify the book owner, permission, optional address-book scope and why
	// the grant was removed (explicit request, account-group deletion or
	// address-book group deletion).
	AuditAddressBookGroupRevoke    = "address_book_group_revoke"
	AuditAddressBookEveryoneRevoke = "address_book_everyone_revoke"
	AuditAddressBookGroupImport    = "address_book_group_import"

	// AuditPolicyObject* and AuditPolicyAssignment* record the central policy
	// authoring layer; the materialised per-device rows still report through
	// the device policy actions above.
	AuditPolicyObjectCreate     = "policy_object_create"
	AuditPolicyObjectUpdate     = "policy_object_update"
	AuditClientStrategyUpdate   = "client_strategy_update"
	AuditClientStrategyReceipt  = "client_strategy_receipt"
	AuditPolicyObjectDelete     = "policy_object_delete"
	AuditPolicyObjectImport     = "policy_object_import"
	AuditPolicyAssignmentCreate = "policy_assignment_create"
	AuditPolicyAssignmentDelete = "policy_assignment_delete"

	// AuditAccessKidRevoke records retiring an issuer key. The key id is in the
	// detail; connected hosts receive the same statement on the event stream.
	AuditAccessKidRevoke = "access_kid_revoke"

	AuditAPITokenCreate = "api_token_create"
	AuditAPITokenRevoke = "api_token_revoke"

	AuditConnectionDisconnect        = "connection_disconnect"
	AuditConnectionDisconnectReceipt = "connection_disconnect_receipt"
)

// auditRetention keeps the table bounded without an external maintenance job.
const auditRetention = 10000

// AuditEvent is one persisted account-security event. Usernames are stored as
// attempted so failed logins for unknown accounts remain visible.
type AuditEvent struct {
	ID        int64
	CreatedAt time.Time
	Username  string
	Action    string
	Detail    string
	ClientIP  string
	HostID    string
	// EventKey identifies a host report across retries, independently of its
	// request timestamp. Empty leaves ordinary account events append-only.
	EventKey string
	// Location is the operator-supplied label for ClientIP. It stays empty
	// when no GeoIP table is configured or the address is not covered.
	Location string
	Success  bool
}

// AuditFilter describes the optional dimensions shared by the account audit
// views. Empty strings leave that dimension unrestricted.
type AuditFilter struct {
	Action   string
	Username string
	HostID   string
	Bounds   TimeBounds
}

func (s *Store) AppendAudit(event AuditEvent) error {
	_, err := s.AppendAuditWithAlarm(event)
	return err
}

// AppendAuditWithAlarm writes the audit event and, when it is classified as an
// alarm, the independent alarm row in one transaction. The returned alarm is
// non-nil only when this call created a new alarm; callers can enqueue it for
// delivery after the transaction commits.
func (s *Store) AppendAuditWithAlarm(event AuditEvent) (*AlarmEvent, error) {
	if strings.TrimSpace(event.Action) == "" {
		return nil, fmt.Errorf("account store %s: append audit: action is empty", s.path)
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	tx, err := s.db.Begin()
	if err != nil {
		return nil, fmt.Errorf("account store %s: begin audit write: %w", s.path, err)
	}
	defer tx.Rollback()
	alarm, err := s.appendAuditTx(tx, event)
	if err != nil {
		return nil, err
	}
	if err := tx.Commit(); err != nil {
		return nil, fmt.Errorf("account store %s: commit audit write: %w", s.path, err)
	}
	return alarm, nil
}

// appendAuditTx writes one audit row and its classified alarm inside the
// caller's transaction, so a store mutation and its success record commit or
// roll back together.
func (s *Store) appendAuditTx(tx *sql.Tx, event AuditEvent) (*AlarmEvent, error) {
	action := strings.TrimSpace(event.Action)
	if action == "" {
		return nil, fmt.Errorf("account store %s: append audit: action is empty", s.path)
	}
	username := strings.TrimSpace(event.Username)
	if username == "" {
		username = "-"
	}
	at := event.CreatedAt
	if at.IsZero() {
		at = s.now().UTC()
	}
	key := strings.TrimSpace(event.EventKey)
	// The SELECT avoids advancing the sequence for routine retries; the
	// unique index also handles simultaneous writers on different servers.
	var id int64
	err := tx.QueryRow(
		`INSERT INTO audit_events (created_at, username, action, detail, client_ip, location, success, host_id, event_key)
		 SELECT ?, ?, ?, ?, ?, ?, ?, ?, ?
		 WHERE ? = '' OR NOT EXISTS (SELECT 1 FROM audit_events WHERE event_key = ?)
		 ON CONFLICT(event_key) WHERE event_key <> '' DO NOTHING
		 RETURNING id`,
		unixMillis(at), username, action, strings.TrimSpace(event.Detail),
		strings.TrimSpace(event.ClientIP), strings.TrimSpace(event.Location), event.Success,
		strings.TrimSpace(event.HostID), key, key, key,
	).Scan(&id)
	if err == sql.ErrNoRows {
		return nil, nil
	}
	if err != nil {
		return nil, fmt.Errorf("account store %s: append audit: %w", s.path, err)
	}
	event.ID = id
	event.Username = username
	createdAt := unixMillis(at)
	alarm, err := appendAlarmForAuditTx(tx, id, event, createdAt)
	if err != nil {
		return nil, fmt.Errorf("account store %s: append security alarm: %w", s.path, err)
	}
	// Conflict races can still leave sequence gaps, so retain actual rows.
	if _, err := tx.Exec(
		`DELETE FROM audit_events WHERE id <
		 (SELECT id FROM audit_events ORDER BY id DESC LIMIT 1 OFFSET ?)`,
		auditRetention-1,
	); err != nil {
		return nil, fmt.Errorf("account store %s: trim audit: %w", s.path, err)
	}
	return alarm, nil
}

// AuditEvents returns the newest events first. Limit defaults to 20 and is
// capped at 500 so an operator cannot accidentally stream the whole table.
func (s *Store) AuditEvents(limit int) ([]AuditEvent, error) {
	return s.AuditEventsFor("", limit)
}

// AuditEventsFor filters by exact action; an empty action returns every kind.
func (s *Store) AuditEventsFor(action string, limit int) ([]AuditEvent, error) {
	return s.AuditEventsForBefore(action, 0, limit)
}

// AuditEventsForBefore returns one page older than beforeID; 0 starts at the
// newest row. The cursor is an ID rather than an offset so rows appended while
// an operator pages do not shift the window.
func (s *Store) AuditEventsForBefore(action string, beforeID int64, limit int) ([]AuditEvent, error) {
	return s.AuditEventsForBeforeRange(action, "", TimeBounds{}, beforeID, limit)
}

// AuditEventsForBeforeRange is AuditEventsForBefore narrowed to an inclusive
// millisecond window and optionally to one username. Usernames are stored as
// attempted, so filtering finds failed logins of existing accounts too.
func (s *Store) AuditEventsForBeforeRange(action, user string, bounds TimeBounds, beforeID int64, limit int) ([]AuditEvent, error) {
	return s.AuditEventsForFilterBefore("", AuditFilter{
		Action: action, Username: user, Bounds: bounds,
	}, beforeID, limit)
}

// AuditEventsForGroupBefore pages the audit trail of one group's members.
// Audit rows carry a username rather than a user id, so membership is resolved
// through the account table; a renamed or deleted user stops matching, which
// is the same rule the rest of the audit view follows.
func (s *Store) AuditEventsForGroupBefore(groupID, action string, beforeID int64, limit int) ([]AuditEvent, error) {
	return s.AuditEventsForGroupBeforeRange(groupID, action, "", TimeBounds{}, beforeID, limit)
}

// AuditEventsForGroupBeforeRange is AuditEventsForGroupBefore narrowed to an
// inclusive millisecond window and optionally to one username.
func (s *Store) AuditEventsForGroupBeforeRange(groupID, action, user string, bounds TimeBounds, beforeID int64, limit int) ([]AuditEvent, error) {
	return s.AuditEventsForFilterBefore(groupID, AuditFilter{
		Action: action, Username: user, Bounds: bounds,
	}, beforeID, limit)
}

// AuditEventsForFilterBefore combines an optional account-group scope with
// action, username, host and time filters. Host filtering matches the host_id
// recorded by signed host reports; an empty group keeps the global scope.
func (s *Store) AuditEventsForFilterBefore(groupID string, filter AuditFilter, beforeID int64, limit int) ([]AuditEvent, error) {
	groupID = strings.TrimSpace(groupID)
	action := strings.TrimSpace(filter.Action)
	user := strings.TrimSpace(filter.Username)
	hostID := strings.TrimSpace(filter.HostID)
	clauses := make([]string, 0, 5)
	args := make([]any, 0, 6)
	if groupID != "" {
		if !registry.ValidID(groupID) {
			return nil, ErrInvalidAccountGroupID
		}
		clauses = append(clauses, `username IN (
		SELECT u.username FROM account_group_members m
		JOIN users u ON u.id = m.user_id
		WHERE m.group_id = ?)`)
		args = append(args, groupID)
	}
	if action != "" {
		clauses = append(clauses, "action = ?")
		args = append(args, action)
	}
	if user != "" {
		clauses = append(clauses, "username = ?")
		args = append(args, user)
	}
	if hostID != "" {
		clauses = append(clauses, "host_id = ? COLLATE NOCASE")
		args = append(args, hostID)
	}
	clauses, args = addTimeBounds(clauses, args, "created_at", filter.Bounds)
	return s.auditEvents(clauses, args, beforeID, limit)
}

func (s *Store) auditEvents(clauses []string, args []any, beforeID int64, limit int) ([]AuditEvent, error) {
	if limit <= 0 {
		limit = 20
	}
	if limit > 500 {
		limit = 500
	}
	if beforeID > 0 {
		clauses = append(clauses, "id < ?")
		args = append(args, beforeID)
	}
	where := ""
	if len(clauses) > 0 {
		where = " WHERE " + strings.Join(clauses, " AND ")
	}
	args = append(args, limit)
	query := `SELECT id, created_at, username, action, detail, client_ip, location, success, host_id, event_key
		 FROM audit_events` + where + ` ORDER BY id DESC LIMIT ?`
	s.mu.Lock()
	defer s.mu.Unlock()
	rows, err := s.db.Query(query, args...)
	if err != nil {
		return nil, fmt.Errorf("account store %s: list audit: %w", s.path, err)
	}
	defer rows.Close()
	events := make([]AuditEvent, 0)
	for rows.Next() {
		var (
			event   AuditEvent
			created int64
		)
		if err := rows.Scan(&event.ID, &created, &event.Username, &event.Action,
			&event.Detail, &event.ClientIP, &event.Location, &event.Success,
			&event.HostID, &event.EventKey); err != nil {
			return nil, fmt.Errorf("account store %s: scan audit: %w", s.path, err)
		}
		event.CreatedAt = timeFromMillis(created)
		events = append(events, event)
	}
	if err := rows.Err(); err != nil {
		return nil, fmt.Errorf("account store %s: list audit: %w", s.path, err)
	}
	return events, nil
}
