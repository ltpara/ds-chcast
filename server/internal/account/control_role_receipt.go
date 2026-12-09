package account

import (
	"database/sql"
	"encoding/json"
	"errors"
	"fmt"
	"strings"

	"github.com/ltpara/ds-chcast/server/internal/controlrole"
	"github.com/ltpara/ds-chcast/server/internal/registry"
)

var ErrControlRoleReceiptConflict = errors.New("control receipt conflicts with its original sequence or policy")

type ControlRoleReceipt struct {
	controlrole.Receipt
	Digest       string `json:"digest"`
	ReportedAtMS int64  `json:"reported_at_ms"`
	Current      bool   `json:"current"`
	Changed      bool   `json:"-"`
}

func applyControlRoleReceipts(db *sql.DB) error {
	for _, statement := range []string{
		`CREATE TABLE IF NOT EXISTS control_role_receipts (
			peer_id TEXT NOT NULL, reporter_key TEXT NOT NULL, runtime_id TEXT NOT NULL,
			subject TEXT NOT NULL, sequence BIGINT NOT NULL, serial BIGINT NOT NULL,
			revision TEXT NOT NULL, digest TEXT NOT NULL, receipt_json TEXT NOT NULL,
			reported_at BIGINT NOT NULL,
			PRIMARY KEY(peer_id,reporter_key,runtime_id,subject,sequence))`,
		`CREATE INDEX IF NOT EXISTS control_role_receipts_policy ON control_role_receipts(peer_id,subject,serial,reported_at)`,
	} {
		if _, err := db.Exec(statement); err != nil {
			return err
		}
	}
	return nil
}

// applyControlRoleReceiptPolicyIdentity expands the receipt key to preserve
// distinct policy versions that share a journal runtime, subject and sequence.
// All DDL and copying run in one transaction, so a failed migration leaves the
// v38 table intact. Rebuilding on retry is safe if the schema version record
// was not written after a successful apply.
func applyControlRoleReceiptPolicyIdentity(db *sql.DB) error {
	tx, err := db.Begin()
	if err != nil {
		return fmt.Errorf("begin control role receipt migration: %w", err)
	}
	defer tx.Rollback()
	// Create the stable index only after replacing the old table. PostgreSQL
	// index names are schema-scoped, and a retry after the table replacement
	// must drop the prior index with its table before recreating that name.
	for _, statement := range []string{
		`CREATE TABLE control_role_receipts_v39 (
			peer_id TEXT NOT NULL, reporter_key TEXT NOT NULL, runtime_id TEXT NOT NULL,
			subject TEXT NOT NULL, sequence BIGINT NOT NULL, serial BIGINT NOT NULL,
			revision TEXT NOT NULL, digest TEXT NOT NULL, receipt_json TEXT NOT NULL,
			reported_at BIGINT NOT NULL)`,
		`INSERT INTO control_role_receipts_v39(peer_id,reporter_key,runtime_id,subject,sequence,serial,revision,digest,receipt_json,reported_at)
			SELECT peer_id,reporter_key,runtime_id,subject,sequence,serial,revision,digest,receipt_json,reported_at
			FROM control_role_receipts`,
		`DROP TABLE control_role_receipts`,
		`ALTER TABLE control_role_receipts_v39 RENAME TO control_role_receipts`,
		`CREATE UNIQUE INDEX control_role_receipts_identity ON control_role_receipts(peer_id,reporter_key,runtime_id,subject,sequence,serial,revision)`,
		`CREATE INDEX IF NOT EXISTS control_role_receipts_policy ON control_role_receipts(peer_id,subject,serial,reported_at)`,
	} {
		if _, err := tx.Exec(statement); err != nil {
			return fmt.Errorf("rebuild control role receipt identity: %w", err)
		}
	}
	if err := tx.Commit(); err != nil {
		return fmt.Errorf("commit control role receipt migration: %w", err)
	}
	return nil
}

// The caller verifies the signature against the current registered host key.
// Old receipts remain auditable but cannot activate a newer policy revision.
func (s *Store) RecordControlRoleReceipt(peerID, reporterKey string, receipt controlrole.Receipt) (ControlRoleReceipt, error) {
	encoded, err := controlrole.CanonicalReceipt(receipt)
	if err != nil {
		return ControlRoleReceipt{}, err
	}
	digest, _ := controlrole.ReceiptDigest(receipt)
	if reporterKey == "" {
		return ControlRoleReceipt{}, fmt.Errorf("%w: missing device signer", controlrole.ErrInvalid)
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	tx, err := s.db.Begin()
	if err != nil {
		return ControlRoleReceipt{}, err
	}
	defer tx.Rollback()
	var serial uint64
	var raw string
	if err := tx.QueryRow(`SELECT serial,policy_json FROM control_role_host_policies WHERE peer_id=?`, peerID).Scan(&serial, &raw); err != nil {
		if errors.Is(err, sql.ErrNoRows) {
			return ControlRoleReceipt{}, ErrControlRoleReceiptConflict
		}
		return ControlRoleReceipt{}, err
	}
	var policy ControlRoleHostPolicy
	if err := json.Unmarshal([]byte(raw), &policy); err != nil {
		return ControlRoleReceipt{}, err
	}
	if policy.PeerID != peerID || serial == 0 || serial > uint64(maxControlRoleHostSerial) || len(policy.Scopes) == 0 || len(policy.Scopes) > maxControlRolePolicySubjects {
		return ControlRoleReceipt{}, ErrControlRoleReceiptConflict
	}
	current := false
	known := false
	for _, scope := range policy.Scopes {
		if scope.Subject == receipt.Subject {
			known = true
			current = receipt.PolicySerial == serial && scope.Revision == receipt.Revision
			break
		}
	}
	if !known || receipt.PolicySerial > serial {
		return ControlRoleReceipt{}, ErrControlRoleReceiptConflict
	}
	if recovery := controlRoleRecoveryError(tx, peerID); errors.Is(recovery, ErrControlRoleRecoveryRequired) {
		current = false
	} else if recovery != nil {
		return ControlRoleReceipt{}, recovery
	}
	var previous string
	var reported int64
	err = tx.QueryRow(`SELECT digest,reported_at FROM control_role_receipts WHERE peer_id=? AND reporter_key=? AND runtime_id=? AND subject=? AND sequence=? AND serial=? AND revision=?`,
		peerID, reporterKey, receipt.RuntimeID, receipt.Subject, receipt.Sequence, receipt.PolicySerial, receipt.Revision).Scan(&previous, &reported)
	if err == nil {
		if previous != digest {
			return ControlRoleReceipt{}, ErrControlRoleReceiptConflict
		}
		return ControlRoleReceipt{Receipt: receipt, Digest: digest, ReportedAtMS: reported, Current: current}, nil
	}
	if !errors.Is(err, sql.ErrNoRows) {
		return ControlRoleReceipt{}, err
	}
	var count int
	if err := tx.QueryRow(`SELECT COUNT(*) FROM control_role_receipts WHERE peer_id=?`, peerID).Scan(&count); err != nil {
		return ControlRoleReceipt{}, err
	}
	if count >= 65536 {
		return ControlRoleReceipt{}, ErrControlRoleQuota
	}
	reported = s.now().UTC().UnixMilli()
	result, err := tx.Exec(`INSERT INTO control_role_receipts(peer_id,reporter_key,runtime_id,subject,sequence,serial,revision,digest,receipt_json,reported_at)
		SELECT ?,?,?,?,?,?,?,?,?,? WHERE EXISTS (SELECT 1 FROM control_role_host_policies WHERE peer_id=? AND serial=?)
		ON CONFLICT(peer_id,reporter_key,runtime_id,subject,sequence,serial,revision) DO NOTHING`, peerID, reporterKey, receipt.RuntimeID, receipt.Subject,
		receipt.Sequence, receipt.PolicySerial, receipt.Revision, digest, string(encoded), reported, peerID, serial)
	if err != nil {
		return ControlRoleReceipt{}, err
	}
	changed, err := result.RowsAffected()
	if err != nil {
		return ControlRoleReceipt{}, err
	}
	if changed != 1 {
		return ControlRoleReceipt{}, ErrControlRoleReceiptConflict
	}
	if err := tx.Commit(); err != nil {
		return ControlRoleReceipt{}, err
	}
	return ControlRoleReceipt{Receipt: receipt, Digest: digest, ReportedAtMS: reported, Current: current, Changed: true}, nil
}

// ControlRoleReceipts returns the newest persisted receipts for one managed
// host. The bounded host-scoped query is intended for the management console;
// it never exposes the device key that signed a receipt.
func (s *Store) ControlRoleReceipts(peerID, subject string, limit int) ([]ControlRoleReceipt, error) {
	peerID, subject = strings.TrimSpace(peerID), strings.TrimSpace(subject)
	if !registry.ValidID(peerID) || limit < 1 || limit > 500 {
		return nil, fmt.Errorf("invalid control receipt query")
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	tx, err := s.db.Begin()
	if err != nil {
		return nil, err
	}
	defer tx.Rollback()
	var serial uint64
	var raw string
	err = tx.QueryRow(`SELECT serial,policy_json FROM control_role_host_policies WHERE peer_id=?`, peerID).Scan(&serial, &raw)
	if err != nil && !errors.Is(err, sql.ErrNoRows) {
		return nil, err
	}
	policy := ControlRoleHostPolicy{}
	if err == nil {
		if err := json.Unmarshal([]byte(raw), &policy); err != nil || policy.PeerID != peerID {
			return nil, errors.New("invalid persisted control role host policy")
		}
	}
	rows, err := tx.Query(`SELECT receipt_json,digest,reported_at FROM control_role_receipts
		WHERE peer_id=? AND (?='' OR subject=?)
		ORDER BY reported_at DESC,sequence DESC,serial DESC,revision DESC,runtime_id DESC,reporter_key DESC,subject DESC LIMIT ?`,
		peerID, subject, subject, limit)
	if err != nil {
		return nil, err
	}
	out := make([]ControlRoleReceipt, 0)
	for rows.Next() {
		var item ControlRoleReceipt
		var encoded string
		if err := rows.Scan(&encoded, &item.Digest, &item.ReportedAtMS); err != nil {
			rows.Close()
			return nil, err
		}
		if err := json.Unmarshal([]byte(encoded), &item.Receipt); err != nil {
			rows.Close()
			return nil, fmt.Errorf("decode persisted control role receipt: %w", err)
		}
		for _, scope := range policy.Scopes {
			if scope.Subject == item.Subject && serial == item.PolicySerial && scope.Revision == item.Revision {
				item.Current = true
				break
			}
		}
		out = append(out, item)
	}
	if err := rows.Err(); err != nil {
		rows.Close()
		return nil, err
	}
	rows.Close()
	if recovery := controlRoleRecoveryError(tx, peerID); errors.Is(recovery, ErrControlRoleRecoveryRequired) {
		for i := range out {
			out[i].Current = false
		}
	} else if recovery != nil {
		return nil, recovery
	}
	if err := tx.Commit(); err != nil {
		return nil, err
	}
	return out, nil
}
