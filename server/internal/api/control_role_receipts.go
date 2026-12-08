package api

import (
	"net/http"
	"strconv"
	"strings"

	"github.com/ltpara/ds-chcast/server/internal/account"
	"github.com/ltpara/ds-chcast/server/internal/controlrole"
	"github.com/ltpara/ds-chcast/server/internal/identity"
)

func (s *server) listControlRoleReceipts(w http.ResponseWriter, r *http.Request) {
	if _, ok := s.rolePrincipal(w, r, account.PermissionControlRolesRead); !ok {
		return
	}
	peerID := strings.TrimSpace(r.URL.Query().Get("peer_id"))
	if peerID == "" {
		writeError(w, http.StatusBadRequest, "peer_id is required")
		return
	}
	limit, ok := intQuery(w, r, "limit", 100, 1, 500)
	if !ok {
		return
	}
	receipts, err := s.cfg.Accounts.ControlRoleReceipts(peerID, r.URL.Query().Get("subject"), limit)
	if err != nil {
		s.writeControlRoleError(w, err)
		return
	}
	w.Header().Set("Cache-Control", "no-store")
	writeJSON(w, http.StatusOK, map[string]any{"receipts": receipts})
}

// getOwnControlRoleReceipt exposes only the authenticated account's newest
// receipt for one device. The management history endpoint remains separately
// protected by control_roles.read.
func (s *server) getOwnControlRoleReceipt(w http.ResponseWriter, r *http.Request) {
	principal, ok := s.consolePrincipalFor(w, r, "", account.TokenResourceDevices)
	if !ok {
		return
	}
	if principal.User.ID == "" || principal.Actor == "server-key" {
		writeError(w, http.StatusForbidden, "account login required")
		return
	}
	receipts, err := s.cfg.Accounts.ControlRoleReceipts(r.PathValue("peer"), principal.User.ID, 1)
	if err != nil {
		s.writeControlRoleError(w, err)
		return
	}
	w.Header().Set("Cache-Control", "no-store")
	var latest *account.ControlRoleReceipt
	if len(receipts) != 0 {
		latest = &receipts[0]
	}
	writeJSON(w, http.StatusOK, map[string]any{"receipt": latest})
}

func (s *server) reportControlRoleReceipt(w http.ResponseWriter, r *http.Request) {
	if !s.hostAuthorized(r) {
		writeError(w, http.StatusUnauthorized, "host credential required")
		return
	}
	var request struct {
		Receipt   controlrole.Receipt `json:"receipt"`
		Timestamp int64               `json:"timestamp"`
		Signature string              `json:"signature"`
	}
	if err := decodeBody(w, r, &request); err != nil {
		writeError(w, http.StatusBadRequest, err.Error())
		return
	}
	encoded, err := controlrole.CanonicalReceipt(request.Receipt)
	if err != nil {
		writeError(w, http.StatusBadRequest, err.Error())
		return
	}
	peer := r.PathValue("peer")
	key := s.verifyHostClientStrategy(w, r, request.Timestamp, request.Signature, identity.HostControlRoleReceiptMessage(peer, encoded, request.Timestamp))
	if key == "" {
		return
	}
	receipt, err := s.cfg.Accounts.RecordControlRoleReceipt(peer, key, request.Receipt)
	if err != nil {
		s.writeControlRoleError(w, err)
		return
	}
	if receipt.Changed {
		s.recordAudit(r, "host", account.AuditControlRoleReceipt, "control role receipt "+peer+" subject "+receipt.Subject+
			" serial "+strconv.FormatUint(receipt.PolicySerial, 10)+" "+receipt.State+" source "+receipt.SourceHead, receipt.State == "complete")
	}
	w.Header().Set("Cache-Control", "no-store")
	writeJSON(w, http.StatusOK, receipt)
}
