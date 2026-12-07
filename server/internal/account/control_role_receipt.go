package account

import (
	"database/sql"
	"encoding/json"
	"errors"
	"fmt"

	"github.com/ltpara/ds-chcast/server/internal/controlrole"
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
	} else if recovery != nil { return ControlRoleReceipt{}, recovery }
	var previous string
	var reported int64
	err = tx.QueryRow(`SELECT digest,reported_at FROM control_role_receipts WHERE peer_id=? AND reporter_key=? AND runtime_id=? AND subject=? AND sequence=?`,
		peerID, reporterKey, receipt.RuntimeID, receipt.Subject, receipt.Sequence).Scan(&previous, &reported)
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
		ON CONFLICT(peer_id,reporter_key,runtime_id,subject,sequence) DO NOTHING`, peerID, reporterKey, receipt.RuntimeID, receipt.Subject,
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
