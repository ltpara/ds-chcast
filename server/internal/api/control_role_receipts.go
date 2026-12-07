package api

import (
	"net/http"
	"strconv"

	"github.com/ltpara/ds-chcast/server/internal/account"
	"github.com/ltpara/ds-chcast/server/internal/controlrole"
	"github.com/ltpara/ds-chcast/server/internal/identity"
)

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
