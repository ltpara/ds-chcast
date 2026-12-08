package account

import (
	"crypto/sha256"
	"database/sql"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"strings"
	"sync"
	"time"

	"github.com/ltpara/ds-chcast/server/internal/controlrole"
	"github.com/ltpara/ds-chcast/server/internal/registry"
)

const maxControlRolePolicySubjects = 512

// Host policy serials stay inside the JSON-safe integer range; CRP1, the agent
// guard and the native guard all accept any value up to int64 max.
const maxControlRoleHostSerial int64 = 9007199254740991

// A host may report a serial ahead of the database only after a restore. The
// report is signed by the host key, but it is still bounded so a host cannot
// push its own row towards exhaustion: legitimate serials never exceed the
// issuing server's wall clock in milliseconds by more than this skew.
const maxControlRoleSerialAheadMS = int64(24 * time.Hour / time.Millisecond)

// controlRolePolicyRetry bounds how often a deferred refresh is retried.
const controlRolePolicyRetry = 5 * time.Second

var (
	ErrControlRoleDeviceUnmanaged  = errors.New("control role binding requires a centrally managed device")
	ErrControlRoleSerialUntrusted  = errors.New("reported control role serial is outside the trusted range")
	ErrControlRoleRecoveryRequired = errors.New("host control role state requires recovery after a database rollback")
)

// controlPolicyState is per-process bookkeeping. Current is false until a
// refresh succeeded in this process, so a restart re-materializes once instead
// of trusting rows a failed (deferred) refresh left stale before the restart.
type controlPolicyState struct {
	mu        sync.Mutex
	current   bool
	err       error
	retryAt   time.Time
	nextID    uint64
	listeners map[uint64]func(map[string]uint64)
}

// Seed a new history from the clock, then advance only by one. A clock jump
// must not automatically promote restored authorization content above a
// host's high-water mark. Detected rollback is isolated separately below.
func nextControlRoleHostSerial(stored, nowMS int64) (int64, error) {
	if stored < 0 || stored >= maxControlRoleHostSerial {
		return 0, errors.New("control role host serial is invalid or exhausted")
	}
	next := stored + 1
	if stored == 0 && nowMS > next {
		next = nowMS
	}
	if next > maxControlRoleHostSerial {
		return 0, errors.New("control role host serial is invalid or exhausted")
	}
	return next, nil
}

func applyControlRoleRecovery(db *sql.DB) error {
	_, err := db.Exec(`CREATE TABLE IF NOT EXISTS control_role_host_recovery (
		peer_id TEXT PRIMARY KEY, reported_serial BIGINT NOT NULL,
		database_serial BIGINT NOT NULL, detected_at BIGINT NOT NULL
	)`)
	return err
}

// The marker has no FK to a materialized policy: even a restore that lost
// the entire history must stay isolated when later mutations recreate it.
func controlRoleRecoveryError(q interface{ QueryRow(string, ...any) *sql.Row }, peerID string) error {
	var serial int64
	err := q.QueryRow(`SELECT reported_serial FROM control_role_host_recovery WHERE peer_id=?`, peerID).Scan(&serial)
	if errors.Is(err, sql.ErrNoRows) {
		return nil
	}
	if err != nil {
		return err
	}
	return ErrControlRoleRecoveryRequired
}

// CheckControlRoleHostRecovery gates all ordinary admissions, including
// accounts without a role history. Ordinary writes never clear this marker.
func (s *Store) CheckControlRoleHostRecovery(peerID string) error {
	return controlRoleRecoveryError(s.db, peerID)
}

// These histories deliberately have no users FK. A deleted account and an
// unbound account must remain in every subsequent complete host snapshot.
// Refuse new histories at the bound; never silently prune a known subject.
const maxControlRoleSubjectHistories = 8192

type ControlRolePolicyScope struct {
	Subject           string `json:"subject"`
	Revision          string `json:"revision"`
	Enabled           uint32 `json:"enabled"`
	Disabled          uint32 `json:"disabled"`
	PermissionCeiling uint32 `json:"permission_ceiling"`
	State             string `json:"state"`
}

// ControlRoleHostPolicy is durable unsigned state, not an application receipt.
// The API signs the whole snapshot for its configured issuer and exact host.
type ControlRoleHostPolicy struct {
	PeerID            string                   `json:"peer_id"`
	Serial            uint64                   `json:"serial"`
	Managed           bool                     `json:"managed"`
	Mode              string                   `json:"mode"`
	PolicyVersion     uint32                   `json:"policy_version"`
	PermissionCeiling uint32                   `json:"permission_ceiling"`
	UpdatedAtMS       int64                    `json:"updated_at_ms"`
	Scopes            []ControlRolePolicyScope `json:"scopes"`
}

func applyControlRolePolicies(db *sql.DB) error {
	// The v35 data materializer is also used during fresh upgrades; prepare
	// its v36 recovery guard before it starts (v36 remains idempotent).
	if err := applyControlRoleRecovery(db); err != nil {
		return err
	}
	// Policy materialization consults group bindings from this schema onward.
	// Migration 38 repeats the idempotent creation for databases already at v37.
	if err := applyControlRoleGroupBindings(db); err != nil {
		return err
	}
	for _, statement := range []string{
		`CREATE TABLE IF NOT EXISTS control_role_subjects (
			user_id TEXT NOT NULL, peer_id TEXT NOT NULL, revision TEXT NOT NULL,
			PRIMARY KEY(user_id,peer_id)
		)`,
		`CREATE INDEX IF NOT EXISTS control_role_subjects_peer ON control_role_subjects(peer_id,user_id)`,
		`INSERT INTO control_role_subjects(user_id,peer_id,revision)
			SELECT user_id,peer_id,MIN(revision) FROM control_role_bindings GROUP BY user_id,peer_id
			ON CONFLICT(user_id,peer_id) DO NOTHING`,
		`CREATE TABLE IF NOT EXISTS control_role_host_policies (
			peer_id TEXT PRIMARY KEY, serial BIGINT NOT NULL, policy_json TEXT NOT NULL
		)`,
	} {
		if _, err := db.Exec(statement); err != nil {
			return fmt.Errorf("create control role policy state: %w", err)
		}
	}
	tx, err := db.Begin()
	if err != nil {
		return err
	}
	defer tx.Rollback()
	if _, err := tx.Exec(`UPDATE control_role_state SET generation=generation WHERE id=1`); err != nil {
		return err
	}
	if _, err := refreshControlRolePoliciesTx(tx, time.Now().UnixMilli()); err != nil {
		return err
	}
	return tx.Commit()
}

// commitControlRoleMutation refreshes before the transaction commits. Roles,
// histories, account state/caps and materialized device-policy changes use the
// same database writer lock, so no server can sign a torn snapshot or allocate
// a competing serial. An unchanged host keeps its serial and scoped revisions.
// A refresh failure fails the whole mutation; use it for anything that can
// widen access.
func (s *Store) commitControlRoleMutation(tx *sql.Tx) error {
	changed, err := refreshControlRolePoliciesTx(tx, time.Now().UnixMilli())
	if err != nil {
		return err
	}
	if err := tx.Commit(); err != nil {
		return err
	}
	s.controlRolePoliciesCurrent(changed)
	return nil
}

// commitNarrowingControlRoleMutation is for security actions that only remove
// access (ban, account deletion, a narrower cap or device policy). Those must
// never be blocked by an unrelated unreadable role row, a quota or an exhausted
// serial. The refresh runs inside a savepoint: on failure only the policy
// writes roll back, the security change and an audit record commit, and the
// refresh is retried later. Meanwhile issuance already reads the new account
// state and epoch, so the subject's new tickets no longer match the stale host
// revision and fail closed.
func (s *Store) commitNarrowingControlRoleMutation(tx *sql.Tx, operation string) error {
	if _, err := tx.Exec(`SAVEPOINT control_role_policy_refresh`); err != nil {
		return err
	}
	changed, refreshErr := refreshControlRolePoliciesTx(tx, time.Now().UnixMilli())
	if refreshErr != nil {
		if _, err := tx.Exec(`ROLLBACK TO SAVEPOINT control_role_policy_refresh`); err != nil {
			return err
		}
		detail := normalizeText("deferred host control role policy refresh after "+operation+": "+refreshErr.Error(), maxPolicyDetail)
		if _, err := s.appendAuditTx(tx, AuditEvent{Username: "system", Action: AuditControlRolePolicyDeferred, Detail: detail}); err != nil {
			return err
		}
	} else if _, err := tx.Exec(`RELEASE SAVEPOINT control_role_policy_refresh`); err != nil {
		return err
	}
	if err := tx.Commit(); err != nil {
		return err
	}
	if refreshErr != nil {
		s.controlRolePoliciesDeferred(refreshErr)
		return nil
	}
	s.controlRolePoliciesCurrent(changed)
	return nil
}

func (s *Store) controlRolePoliciesCurrent(changed map[string]uint64) {
	s.controlPolicy.mu.Lock()
	s.controlPolicy.current, s.controlPolicy.err = true, nil
	s.controlPolicy.mu.Unlock()
	s.notifyControlRolePolicies(changed)
}

func (s *Store) notifyControlRolePolicies(changed map[string]uint64) {
	if len(changed) == 0 {
		return
	}
	s.controlPolicy.mu.Lock()
	listeners := make([]func(map[string]uint64), 0, len(s.controlPolicy.listeners))
	for _, listener := range s.controlPolicy.listeners {
		listeners = append(listeners, listener)
	}
	s.controlPolicy.mu.Unlock()
	for _, listener := range listeners {
		listener(changed)
	}
}

func (s *Store) controlRolePoliciesDeferred(err error) {
	s.controlPolicy.mu.Lock()
	s.controlPolicy.current, s.controlPolicy.err = false, err
	s.controlPolicy.mu.Unlock()
}

// OnControlRolePolicyChange registers fn for committed host policy changes in
// this process. The map holds each changed host's new serial. Callbacks run
// synchronously after commit and must not call back into the Store. Other
// servers sharing the database are not notified; they rely on their probe.
func (s *Store) OnControlRolePolicyChange(fn func(map[string]uint64)) (cancel func()) {
	s.controlPolicy.mu.Lock()
	defer s.controlPolicy.mu.Unlock()
	if s.controlPolicy.listeners == nil {
		s.controlPolicy.listeners = map[uint64]func(map[string]uint64){}
	}
	s.controlPolicy.nextID++
	id := s.controlPolicy.nextID
	s.controlPolicy.listeners[id] = fn
	return func() {
		s.controlPolicy.mu.Lock()
		delete(s.controlPolicy.listeners, id)
		s.controlPolicy.mu.Unlock()
	}
}

// beginControlRolePolicyWrite takes the same writer row lock as a control role
// mutation without advancing the global generation, for writes that only
// re-materialize or re-number host snapshots.
func (s *Store) beginControlRolePolicyWrite() (*sql.Tx, error) {
	tx, err := s.db.Begin()
	if err != nil {
		return nil, err
	}
	result, err := tx.Exec(`UPDATE control_role_state SET generation=generation WHERE id=1`)
	if err == nil {
		var affected int64
		if affected, err = result.RowsAffected(); err == nil && affected != 1 {
			err = errors.New("control role generation is missing")
		}
	}
	if err != nil {
		tx.Rollback()
		return nil, err
	}
	return tx, nil
}

// RefreshDeferredControlRolePolicies re-materializes host role policies when
// this process has not refreshed successfully yet: after start, or after a
// narrowing action deferred a failed refresh. It is a no-op while current and
// is attempted at most once per controlRolePolicyRetry while failing.
func (s *Store) RefreshDeferredControlRolePolicies() error {
	now := time.Now()
	s.controlPolicy.mu.Lock()
	if s.controlPolicy.current || now.Before(s.controlPolicy.retryAt) {
		s.controlPolicy.mu.Unlock()
		return nil
	}
	s.controlPolicy.retryAt = now.Add(controlRolePolicyRetry)
	s.controlPolicy.mu.Unlock()

	s.mu.Lock()
	defer s.mu.Unlock()
	tx, err := s.beginControlRolePolicyWrite()
	if err != nil {
		s.controlRolePoliciesDeferred(err)
		return err
	}
	defer tx.Rollback()
	changed, err := refreshControlRolePoliciesTx(tx, now.UnixMilli())
	if err == nil {
		err = tx.Commit()
	}
	if err != nil {
		s.controlRolePoliciesDeferred(err)
		return err
	}
	s.controlRolePoliciesCurrent(changed)
	return nil
}

// ObserveControlRoleHostPolicySerial compares a signature-verified host
// cursor with the database under the policy writer lock. An older or missing
// row is durably isolated, never renumbered: the database no longer contains
// enough trusted information to reconstruct withdrawn authorizations.
func (s *Store) ObserveControlRoleHostPolicySerial(peerID string, reported uint64) error {
	peerID = strings.TrimSpace(peerID)
	if !registry.ValidID(peerID) {
		return ErrInvalidPeerID
	}
	nowMS := time.Now().UnixMilli()
	if reported >= uint64(maxControlRoleHostSerial) || int64(reported) > nowMS+maxControlRoleSerialAheadMS {
		return ErrControlRoleSerialUntrusted
	}
	// Most subscriptions are current: keep their check read-only, without
	// queuing behind the writer mutex. Recheck rollback under the lock below.
	serialProbe, err := s.ControlRoleHostPolicySerial(peerID)
	if err != nil {
		return err
	}
	if serialProbe >= reported {
		return nil
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	tx, err := s.beginControlRolePolicyWrite()
	if err != nil {
		return err
	}
	defer tx.Rollback()
	if err := controlRoleRecoveryError(tx, peerID); err != nil {
		return err
	}
	var serial int64
	err = tx.QueryRow(`SELECT serial FROM control_role_host_policies WHERE peer_id=?`, peerID).Scan(&serial)
	if errors.Is(err, sql.ErrNoRows) {
		serial, err = 0, nil
	}
	if err != nil {
		return err
	}
	if serial >= int64(reported) {
		return nil
	}
	if _, err := tx.Exec(`INSERT INTO control_role_host_recovery(peer_id,reported_serial,database_serial,detected_at)
		VALUES(?,?,?,?)`, peerID, int64(reported), serial, nowMS); err != nil {
		return err
	}
	if _, err := s.appendAuditTx(tx, AuditEvent{Username: "host", HostID: peerID,
		Action: AuditControlRoleRecoveryRequired,
		Detail: fmt.Sprintf("isolated restored control role state: database serial %d, verified host serial %d", serial, reported)}); err != nil {
		return err
	}
	if err := tx.Commit(); err != nil {
		return err
	}
	return ErrControlRoleRecoveryRequired
}

// DeferredControlRolePolicyError reports the last refresh failure that a
// narrowing action deferred; nil once a later refresh succeeded.
func (s *Store) DeferredControlRolePolicyError() error {
	s.controlPolicy.mu.Lock()
	defer s.controlPolicy.mu.Unlock()
	return s.controlPolicy.err
}

func rememberControlRoleSubjectTx(tx *sql.Tx, userID, peerID string) error {
	var exists int
	if err := tx.QueryRow(`SELECT COUNT(*) FROM control_role_subjects WHERE user_id=? AND peer_id=?`, userID, peerID).Scan(&exists); err != nil {
		return err
	}
	if exists == 0 {
		var total, onHost int
		if err := tx.QueryRow(`SELECT COUNT(*) FROM control_role_subjects`).Scan(&total); err != nil {
			return err
		}
		if err := tx.QueryRow(`SELECT COUNT(*) FROM control_role_subjects WHERE peer_id=?`, peerID).Scan(&onHost); err != nil {
			return err
		}
		if total >= maxControlRoleSubjectHistories || onHost >= maxControlRolePolicySubjects {
			return ErrControlRoleQuota
		}
	}
	revision, err := newRandomHex(16)
	if err != nil {
		return err
	}
	_, err = tx.Exec(`INSERT INTO control_role_subjects(user_id,peer_id,revision) VALUES(?,?,?)
		ON CONFLICT(user_id,peer_id) DO UPDATE SET revision=excluded.revision`, userID, peerID, revision)
	return err
}

// Every effective account transition gets a fresh subject incarnation. An ABA
// cap/ban transition therefore cannot revive a ticket from before withdrawal.
func renewControlRoleSubjectEpochsTx(tx *sql.Tx, userID string) error {
	revision, err := newRandomHex(16)
	if err != nil {
		return err
	}
	_, err = tx.Exec(`UPDATE control_role_subjects SET revision=? WHERE user_id=?`, revision, userID)
	return err
}

func controlRolePolicyScope(userID, peerID, epoch string, bindings []ControlRoleBinding,
	roles []ControlRole, admission DeviceAdmission, missing, banned bool) (ControlRolePolicyScope, error) {
	bound := uniqueControlRoleIDs(bindings)
	limits := controlrole.Limits{Host: controlrole.KnownMask, Consent: controlrole.KnownMask}
	ceiling := admission.PermissionCeiling & controlrole.KnownMask
	if admission.PermissionCeilingSet {
		limits.Account = &ceiling
	}
	result, err := controlrole.Resolve(controlRoleGraph(roles), bound, controlrole.KnownMask, limits)
	if err != nil {
		return ControlRolePolicyScope{}, err
	}
	state := "bound"
	if len(bindings) == 0 {
		state = "unbound"
	}
	if !admission.Managed {
		state = "unmanaged"
	}
	if banned {
		state = "banned"
	}
	if missing {
		state = "deleted"
	}
	// Bindings and the role result contain incarnations. Admission deliberately
	// omits Allowed: the server's owner exception is separately checked against
	// the registry, and the signed base device policy enforces its own version.
	encoded, err := json.Marshal(struct {
		Domain, Subject, Peer, Epoch, State string
		Managed                             bool
		PolicyVersion                       uint32
		CeilingSet                          bool
		Ceiling                             uint32
		Bindings                            []ControlRoleBinding
		RoleDigest                          string
	}{"chast-control-role-policy-subject-v1", userID, peerID, epoch, state,
		admission.Managed, admission.PolicyVersion, admission.PermissionCeilingSet,
		admission.PermissionCeiling, bindings, result.Digest})
	if err != nil {
		return ControlRolePolicyScope{}, err
	}
	digest := sha256.Sum256(encoded)
	scope := ControlRolePolicyScope{Subject: userID, Revision: hex.EncodeToString(digest[:]),
		PermissionCeiling: result.Permissions, State: state}
	catalog := controlrole.Catalog()
	for index, decision := range result.Decisions {
		bit := catalog[index].Permission
		if decision.State == controlrole.Enable {
			scope.Enabled |= bit
		} else if decision.State == controlrole.Disable {
			scope.Disabled |= bit
		}
	}
	if missing || banned || !admission.Managed {
		scope.Enabled, scope.Disabled, scope.PermissionCeiling = 0, controlrole.KnownMask, 0
	}
	return scope, nil
}

// Bulk reads precede computation; the transaction's single connection never
// has a live Rows iterator when it performs another query or writes state.
// It returns the new serial of every host whose snapshot changed.
func refreshControlRolePoliciesTx(tx *sql.Tx, nowMS int64) (map[string]uint64, error) {
	type subject struct {
		userID, peerID, epoch string
		missing, banned       bool
		cap                   uint32
	}
	rows, err := tx.Query(`SELECT h.user_id,h.peer_id,h.revision,u.id,COALESCE(u.banned,TRUE),
		COALESCE(u.session_permission_ceiling,0) FROM control_role_subjects h
		LEFT JOIN users u ON u.id=h.user_id ORDER BY h.peer_id,h.user_id`)
	if err != nil {
		return nil, err
	}
	subjects := []subject{}
	for rows.Next() {
		var item subject
		var id sql.NullString
		var cap int64
		if err := rows.Scan(&item.userID, &item.peerID, &item.epoch, &id, &item.banned, &cap); err != nil {
			rows.Close()
			return nil, err
		}
		item.missing, item.cap = !id.Valid, uint32(cap)
		subjects = append(subjects, item)
		if len(subjects) > maxControlRoleSubjectHistories {
			rows.Close()
			return nil, ErrControlRoleQuota
		}
	}
	err = rows.Err()
	rows.Close()
	if err != nil || len(subjects) == 0 {
		return nil, err
	}
	roles, err := readControlRoles(tx)
	if err != nil {
		return nil, err
	}
	bindings, err := readEffectiveControlRoleBindings(tx, "", "")
	if err != nil {
		return nil, err
	}
	bySubject := map[[2]string][]ControlRoleBinding{}
	for _, binding := range bindings {
		key := [2]string{binding.UserID, binding.PeerID}
		bySubject[key] = append(bySubject[key], binding)
	}
	basePolicies := map[string]ControlRoleHostPolicy{}
	rows, err = tx.Query(`SELECT peer_id,mode,policy_version,permission_ceiling,updated_at FROM device_policies ORDER BY peer_id`)
	if err != nil {
		return nil, err
	}
	for rows.Next() {
		var base ControlRoleHostPolicy
		var cap int64
		if err := rows.Scan(&base.PeerID, &base.Mode, &base.PolicyVersion, &cap, &base.UpdatedAtMS); err != nil {
			rows.Close()
			return nil, err
		}
		base.Managed, base.PermissionCeiling = true, uint32(cap)
		basePolicies[base.PeerID] = base
	}
	err = rows.Err()
	rows.Close()
	if err != nil {
		return nil, err
	}
	byHost := map[string][]ControlRolePolicyScope{}
	peers := []string{}
	for _, item := range subjects {
		base := basePolicies[item.peerID]
		admission := DeviceAdmission{Managed: base.Managed, PolicyVersion: base.PolicyVersion,
			PermissionCeiling: base.PermissionCeiling, PermissionCeilingSet: base.PermissionCeiling != 0}
		admission.PermissionCeilingSet = admission.PermissionCeilingSet || item.cap != 0
		admission.PermissionCeiling = intersectPermissionCeilings(admission.PermissionCeiling, item.cap)
		bound := bySubject[[2]string{item.userID, item.peerID}]
		if bound == nil {
			bound = []ControlRoleBinding{}
		}
		scope, err := controlRolePolicyScope(item.userID, item.peerID, item.epoch, bound, roles, admission, item.missing, item.banned)
		if err != nil {
			return nil, err
		}
		if _, exists := byHost[item.peerID]; !exists {
			peers = append(peers, item.peerID)
		}
		byHost[item.peerID] = append(byHost[item.peerID], scope)
		if len(byHost[item.peerID]) > maxControlRolePolicySubjects {
			return nil, ErrControlRoleQuota
		}
	}
	changed := map[string]uint64{}
	for _, peerID := range peers {
		// Other hosts and security narrowing mutations continue to work;
		// this host's untrusted materialized snapshot stays frozen.
		if err := controlRoleRecoveryError(tx, peerID); errors.Is(err, ErrControlRoleRecoveryRequired) {
			continue
		} else if err != nil {
			return nil, err
		}
		base := basePolicies[peerID]
		base.PeerID, base.Scopes = peerID, byHost[peerID]
		encoded, err := json.Marshal(base)
		if err != nil {
			return nil, err
		}
		var serial int64
		var previous string
		err = tx.QueryRow(`SELECT serial,policy_json FROM control_role_host_policies WHERE peer_id=?`, peerID).Scan(&serial, &previous)
		var next int64
		if errors.Is(err, sql.ErrNoRows) {
			// A first row is time-derived too: a restored database may lack a
			// row that a host already accepted at a higher serial.
			if next, err = nextControlRoleHostSerial(0, nowMS); err == nil {
				_, err = tx.Exec(`INSERT INTO control_role_host_policies(peer_id,serial,policy_json) VALUES(?,?,?)`, peerID, next, string(encoded))
			}
		} else if err == nil {
			if serial <= 0 || serial > maxControlRoleHostSerial {
				return nil, errors.New("control role host serial is invalid")
			}
			if previous == string(encoded) {
				continue
			}
			if next, err = nextControlRoleHostSerial(serial, nowMS); err == nil {
				_, err = tx.Exec(`UPDATE control_role_host_policies SET serial=?,policy_json=? WHERE peer_id=?`, next, string(encoded), peerID)
			}
		}
		if err != nil {
			return nil, err
		}
		changed[peerID] = uint64(next)
	}
	return changed, nil
}

// ControlRoleHostPolicy returns the last transactionally materialized complete
// snapshot. Nil means this host has never had a role-bound subject.
func (s *Store) ControlRoleHostPolicy(peerID string) (*ControlRoleHostPolicy, error) {
	peerID = strings.TrimSpace(peerID)
	if !registry.ValidID(peerID) {
		return nil, ErrInvalidPeerID
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	if err := controlRoleRecoveryError(s.db, peerID); err != nil {
		return nil, err
	}
	var serial int64
	var raw string
	err := s.db.QueryRow(`SELECT serial,policy_json FROM control_role_host_policies WHERE peer_id=?`, peerID).Scan(&serial, &raw)
	if errors.Is(err, sql.ErrNoRows) {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	policy := &ControlRoleHostPolicy{}
	if err := json.Unmarshal([]byte(raw), policy); err != nil || serial <= 0 || serial > maxControlRoleHostSerial || policy.PeerID != peerID || len(policy.Scopes) == 0 || len(policy.Scopes) > maxControlRolePolicySubjects {
		return nil, errors.New("invalid persisted control role host policy")
	}
	policy.Serial = uint64(serial)
	return policy, nil
}

func (s *Store) KnownControlRoleSubject(userID, peerID string) (bool, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	var count int
	err := s.db.QueryRow(`SELECT COUNT(*) FROM control_role_subjects WHERE user_id=? AND peer_id=?`, userID, peerID).Scan(&count)
	return count != 0, err
}

// ControlRoleHostPolicySerial is the bounded delivery probe. The full policy
// is read atomically again when producing a signed response. It is one
// read-only row lookup and deliberately does not take s.mu, so many waiting
// hosts never queue behind (or block) store writers on the Go-side mutex.
func (s *Store) ControlRoleHostPolicySerial(peerID string) (uint64, error) {
	var serial sql.NullInt64
	var isolated bool
	err := s.db.QueryRow(`SELECT
		(SELECT serial FROM control_role_host_policies WHERE peer_id=?),
		EXISTS(SELECT 1 FROM control_role_host_recovery WHERE peer_id=?)`, peerID, peerID).Scan(&serial, &isolated)
	if err != nil {
		return 0, err
	}
	if isolated {
		return 0, ErrControlRoleRecoveryRequired
	}
	if !serial.Valid {
		return 0, nil
	}
	if serial.Int64 <= 0 || serial.Int64 > maxControlRoleHostSerial {
		return 0, errors.New("invalid control role host serial")
	}
	return uint64(serial.Int64), nil
}
