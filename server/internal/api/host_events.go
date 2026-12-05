package api

import (
	"context"
	"errors"
	"net/http"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/ltpara/ds-chcast/server/internal/account"
	"github.com/ltpara/ds-chcast/server/internal/identity"
	"github.com/ltpara/ds-chcast/server/internal/registry"
)

const (
	// hostEventHistory bounds the per-host replay buffer. Policy and key
	// revocation events are rare, so a reconnect that lands after a long
	// outage still sees the recent ones; an overflowing agent falls back to
	// the policy carried by its next registration.
	hostEventHistory         = 64
	hostEventDefaultWait     = 25 * time.Second
	hostEventMaxWait         = 55 * time.Second
	hostControlProbeInterval = 2 * time.Second
)

// hostEvent is one statement delivered to a host over the event stream.
//
// Two kinds exist:
//   - policy: a device policy was set (Managed=true, Mode/Version filled) or
//     removed (Managed=false). A host applies the file change before acting.
//   - revoke: an issuer key id was retired. Every host must end sessions whose
//     access ticket was signed by that key instead of waiting for the 65 s
//     lease bound.
type hostEvent struct {
	Seq               uint64 `json:"seq"`
	Kind              string `json:"kind"`
	Mode              string `json:"mode,omitempty"`
	PermissionCeiling uint32 `json:"permission_ceiling,omitempty"`
	PolicyVersion     uint32 `json:"policy_version,omitempty"`
	UpdatedAtMS       int64  `json:"updated_at_ms,omitempty"`
	Managed           *bool  `json:"managed,omitempty"`
	Kid               string `json:"kid,omitempty"`
	Reason            string `json:"reason,omitempty"`
	AtMS              int64  `json:"at_ms"`
}

type hostEventsResponse struct {
	Events                   []hostEvent       `json:"events"`
	Cursor                   uint64            `json:"cursor"`
	DevicePolicy             *hostDevicePolicy `json:"device_policy,omitempty"`
	ControlPolicy            string            `json:"control_policy,omitempty"`
	ControlPolicyUnavailable bool              `json:"control_policy_unavailable,omitempty"`
}

// hostEventHub is the in-memory fan-out for hosts that keep a long poll open.
// Events are not durable: the registration response carries the authoritative
// policy, and the 65 s ticket lease (plus refused issuance) bounds the damage
// of a missed key revocation. The hub only shortens that window.
//
// Wakeups are per host: a statement for one host, or a role-policy change on
// it, wakes only that host's long polls. A global wakeup would make every v2
// subscriber re-run its database probe on any host's event.
type hostEventHub struct {
	mu      sync.Mutex
	seq     uint64
	hosts   map[string][]hostEvent
	changed map[string]chan struct{}
}

func newHostEventHub() *hostEventHub {
	return &hostEventHub{
		hosts:   make(map[string][]hostEvent),
		changed: make(map[string]chan struct{}),
	}
}

// changedLocked returns the channel closed on the next wakeup for hostID.
func (h *hostEventHub) changedLocked(hostID string) chan struct{} {
	ch, ok := h.changed[hostID]
	if !ok {
		ch = make(chan struct{})
		h.changed[hostID] = ch
	}
	return ch
}

func (h *hostEventHub) notifyLocked(hostID string) {
	if ch, ok := h.changed[hostID]; ok {
		close(ch)
		delete(h.changed, hostID)
	}
}

func (h *hostEventHub) notifyAllLocked() {
	for hostID, ch := range h.changed {
		close(ch)
		delete(h.changed, hostID)
	}
}

func (h *hostEventHub) publish(hostID string, event hostEvent) {
	h.mu.Lock()
	h.seq++
	event.Seq = h.seq
	if event.AtMS == 0 {
		event.AtMS = time.Now().UnixMilli()
	}
	queue := append(h.hosts[hostID], event)
	if len(queue) > hostEventHistory {
		queue = queue[len(queue)-hostEventHistory:]
	}
	h.hosts[hostID] = queue
	h.notifyLocked(hostID)
	h.mu.Unlock()
}

// publishAll delivers a global revocation to every host that has ever polled
// since this server process started. The map includes hosts with an empty
// queue because subscribe creates the entry before waiting.
func (h *hostEventHub) publishAll(event hostEvent) {
	h.mu.Lock()
	h.seq++
	event.Seq = h.seq
	if event.AtMS == 0 {
		event.AtMS = time.Now().UnixMilli()
	}
	for hostID := range h.hosts {
		queue := append(h.hosts[hostID], event)
		if len(queue) > hostEventHistory {
			queue = queue[len(queue)-hostEventHistory:]
		}
		h.hosts[hostID] = queue
	}
	h.notifyAllLocked()
	h.mu.Unlock()
}

// wait blocks until an event after the cursor arrives, the caller goes away or
// the timeout expires. The first subscription for a host starts at the current
// sequence instead of replaying history: registration already carried the live
// policy, so old statements would only be re-applied. The same applies to a
// cursor ahead of this process's sequence, which covers a server restart. Later
// zeros are real cursors and replay the ring, because a host that has caught up
// may still sit at sequence zero when its first pushed event arrives.
//
// The request context matters for shutdown: without it a host that closed its
// connection would still hold this handler (and an httptest server's Close)
// until the full poll timeout.
func (h *hostEventHub) wait(ctx context.Context, hostID string, after uint64, timeout time.Duration) ([]hostEvent, uint64) {
	return h.waitControl(ctx, hostID, after, timeout, nil)
}

// wakeControl wakes only the long polls of hosts whose committed role-policy
// serial changed. The account store calls it after each such commit.
func (h *hostEventHub) wakeControl(changed map[string]uint64) {
	h.mu.Lock()
	for hostID := range changed {
		h.notifyLocked(hostID)
	}
	h.mu.Unlock()
}

// A missed/local-only wakeup cannot hide a durable policy change. Only v2
// subscribers use this bounded database probe; legacy polls keep their path.
func (h *hostEventHub) waitControl(ctx context.Context, hostID string, after uint64, timeout time.Duration, probe func() bool) ([]hostEvent, uint64) {
	h.mu.Lock()
	_, subscribed := h.hosts[hostID]
	if !subscribed || after > h.seq {
		after = h.seq
	}
	if !subscribed {
		h.hosts[hostID] = nil
	}
	h.mu.Unlock()

	deadline := time.NewTimer(timeout)
	defer deadline.Stop()
	var probeTicks <-chan time.Time
	if probe != nil {
		ticker := time.NewTicker(hostControlProbeInterval)
		defer ticker.Stop()
		probeTicks = ticker.C
	}
	for {
		h.mu.Lock()
		cursor := h.seq
		var pending []hostEvent
		for _, event := range h.hosts[hostID] {
			if event.Seq > after {
				pending = append(pending, event)
			}
		}
		changed := h.changedLocked(hostID)
		h.mu.Unlock()

		if len(pending) > 0 {
			return pending, pending[len(pending)-1].Seq
		}
		if probe != nil && probe() {
			return nil, cursor
		}
		select {
		case <-changed:
		case <-probeTicks:
		case <-ctx.Done():
			return nil, cursor
		case <-deadline.C:
			return nil, cursor
		}
	}
}

func (h *hostEventHub) publishPolicy(peerID string, policy *account.DevicePolicy) {
	managed := policy != nil
	event := hostEvent{Kind: "policy", Managed: &managed}
	if policy != nil {
		event.Mode = policy.Mode
		event.PermissionCeiling = policy.PermissionCeiling
		event.PolicyVersion = policy.PolicyVersion
		event.UpdatedAtMS = policy.UpdatedAt.UnixMilli()
	}
	h.publish(peerID, event)
}

// hostEvents serves the host's revocation stream. The bearer credential is the
// shared host key; the device key signature binds the cursor to this host, so
// one controlled machine cannot read another machine's policy changes.
func (s *server) hostEvents(w http.ResponseWriter, r *http.Request) {
	if !s.hostAuthorized(r) {
		writeError(w, http.StatusUnauthorized, "host credential required")
		return
	}
	hostID := strings.TrimSpace(r.PathValue("id"))
	if !registry.ValidID(hostID) {
		writeError(w, http.StatusBadRequest, "host id must be 1..64 characters of [A-Za-z0-9_.-]")
		return
	}
	record, ok := s.cfg.Registry.Identity(hostID)
	if !ok {
		writeError(w, http.StatusNotFound, "unknown host")
		return
	}
	query := r.URL.Query()
	after, err := strconv.ParseUint(strings.TrimSpace(query.Get("after")), 10, 64)
	if err != nil {
		writeError(w, http.StatusBadRequest, "after must be an unsigned 64-bit integer")
		return
	}
	timestamp, err := strconv.ParseInt(strings.TrimSpace(query.Get("timestamp")), 10, 64)
	if err != nil || timestamp == 0 {
		writeError(w, http.StatusBadRequest, "timestamp is required")
		return
	}
	now := time.Now()
	signedAt := time.Unix(timestamp, 0)
	if now.Sub(signedAt) > maxSkew || signedAt.Sub(now) > maxSkew {
		writeError(w, http.StatusUnauthorized, "subscription timestamp is outside the allowed window")
		return
	}
	pub, err := identity.ParsePublicKey(record.PublicKey)
	if err != nil {
		s.cfg.Logger.Error("host events identity", "id", hostID, "error", err)
		writeError(w, http.StatusInternalServerError, "host identity is unreadable")
		return
	}
	msg := identity.HostEventsSubscribeMessage(hostID, after, timestamp)
	controlQuery, controlProtocol := query["control_serial"]
	var controlSerial uint64
	if controlProtocol {
		if len(controlQuery) != 1 {
			writeError(w, http.StatusBadRequest, "control_serial must occur exactly once")
			return
		}
		controlSerial, err = strconv.ParseUint(controlQuery[0], 10, 64)
		if err != nil {
			writeError(w, http.StatusBadRequest, "control_serial must be an unsigned integer")
			return
		}
		msg = identity.HostEventsControlSubscribeMessage(hostID, after, controlSerial, timestamp)
	}
	if !identity.Verify(pub, msg, query.Get("signature")) {
		writeError(w, http.StatusUnauthorized, "subscription signature was not accepted")
		return
	}
	// Check before the event hub: pending key revocations can bypass its
	// probe, but must never bypass rollback detection or authorize CRP1.
	var controlCursorErr error
	if controlProtocol && s.cfg.Accounts != nil {
		controlCursorErr = s.cfg.Accounts.ObserveControlRoleHostPolicySerial(hostID, controlSerial)
		if controlCursorErr != nil {
			s.cfg.Logger.Warn("host control role cursor unavailable", "id", hostID, "error", controlCursorErr)
		}
	}

	waitFor := hostEventDefaultWait
	if raw := strings.TrimSpace(query.Get("wait_ms")); raw != "" {
		value, err := strconv.Atoi(raw)
		if err != nil || value < 0 {
			writeError(w, http.StatusBadRequest, "wait_ms must be a non-negative integer")
			return
		}
		waitFor = time.Duration(value) * time.Millisecond
		if waitFor > hostEventMaxWait {
			waitFor = hostEventMaxWait
		}
	}

	var probe func() bool
	if controlProtocol {
		probe = func() bool { return s.controlPolicyDeliverable(hostID, controlSerial) }
	}
	events, cursor := s.eventHub.waitControl(r.Context(), hostID, after, waitFor, probe)
	if events == nil {
		events = []hostEvent{}
	}
	w.Header().Set("Cache-Control", "no-store")
	response := hostEventsResponse{Events: events, Cursor: cursor}
	if controlProtocol {
		state, err := s.hostPolicies(hostID)
		if controlCursorErr != nil || err != nil || state.controlErr != nil || (state.control == "" && controlSerial != 0) {
			// Key revocations must still be delivered when the role signer is
			// retired/unavailable. This flag never authorizes policy removal.
			response.ControlPolicyUnavailable = true
		} else if state.control != "" {
			response.DevicePolicy, response.ControlPolicy = state.device, state.control
		}
	}
	writeJSON(w, http.StatusOK, response)
}

// controlPolicyDeliverable is the v2 long-poll probe. It returns true only when
// answering now would hand the host a snapshot it can apply. A serial the host
// cannot receive (no usable signer, unreadable row) waits for the next tick or
// the poll deadline instead of returning at once, which would make the agent
// re-poll in a tight loop. A database serial behind the host's verified one
// means the database was restored from a backup; isolate it rather than
// promoting old authorization content above the host's high-water mark.
func (s *server) controlPolicyDeliverable(hostID string, hostSerial uint64) bool {
	if s.cfg.Accounts == nil {
		return false
	}
	serial, err := s.cfg.Accounts.ControlRoleHostPolicySerial(hostID)
	if err != nil {
		s.cfg.Logger.Debug("control role serial probe", "id", hostID, "error", err)
		return false
	}
	if serial == hostSerial {
		return false
	}
	if serial < hostSerial {
		err := s.cfg.Accounts.ObserveControlRoleHostPolicySerial(hostID, hostSerial)
		s.cfg.Logger.Warn("host holds a newer control role serial than the database; recovery required",
			"id", hostID, "host_serial", hostSerial, "database_serial", serial, "error", err)
		return false
	}
	if serial == 0 {
		return false
	}
	return s.accessIssuer != nil && !s.accessIssuerRevoked()
}

type revokedAccessKidView struct {
	Kid         string `json:"kid"`
	RevokedAtMS int64  `json:"revoked_at_ms"`
	RevokedBy   string `json:"revoked_by,omitempty"`
	Reason      string `json:"reason,omitempty"`
}

func viewRevokedAccessKid(record account.RevokedAccessKid) revokedAccessKidView {
	return revokedAccessKidView{
		Kid:         record.Kid,
		RevokedAtMS: record.RevokedAt.UnixMilli(),
		RevokedBy:   record.RevokedBy,
		Reason:      record.Reason,
	}
}

func (s *server) listRevokedAccessKids(w http.ResponseWriter, r *http.Request) {
	principal, ok := s.consolePrincipalFor(w, r, account.PermissionConnectionsRead, account.TokenResourceDevices)
	if !ok || !requireUnscoped(w, principal) {
		return
	}
	records, err := s.cfg.Accounts.RevokedAccessKids()
	if err != nil {
		s.cfg.Logger.Error("list revoked access keys", "error", err)
		writeError(w, http.StatusInternalServerError, "could not read revoked access keys")
		return
	}
	out := make([]revokedAccessKidView, 0, len(records))
	for _, record := range records {
		out = append(out, viewRevokedAccessKid(record))
	}
	writeJSON(w, http.StatusOK, map[string]any{"kids": out})
}

type revokeAccessKidRequest struct {
	Kid    string `json:"kid"`
	Reason string `json:"reason"`
}

// revokeAccessKid retires one issuer key and pushes the statement to every
// connected host. New tickets cannot be signed with the key afterwards; the
// push ends sessions that are already running instead of waiting for their
// 60-second lease to lapse.
func (s *server) revokeAccessKid(w http.ResponseWriter, r *http.Request) {
	principal, ok := s.consolePrincipalFor(w, r, account.PermissionConnectionsDisconnect, account.TokenResourceDevices)
	if !ok || !requireUnscoped(w, principal) {
		return
	}
	actor := principal.Actor
	var req revokeAccessKidRequest
	if err := decodeBody(w, r, &req); err != nil {
		writeError(w, http.StatusBadRequest, err.Error())
		return
	}
	record, err := s.cfg.Accounts.RevokeAccessKid(req.Kid, actor, req.Reason)
	if err != nil {
		if errors.Is(err, account.ErrInvalidAccessKid) {
			writeError(w, http.StatusBadRequest, err.Error())
			return
		}
		s.cfg.Logger.Error("revoke access key", "kid", req.Kid, "error", err)
		writeError(w, http.StatusInternalServerError, "could not revoke the access key")
		return
	}
	// Never hand out a cached snapshot signed before this revocation.
	s.controlPolicies.clear()
	s.recordAudit(r, actor, account.AuditAccessKidRevoke,
		"revoked access key "+record.Kid+": "+record.Reason, true)
	if s.eventHub != nil {
		s.eventHub.publishAll(hostEvent{
			Kind:   "revoke",
			Kid:    record.Kid,
			Reason: record.Reason,
		})
	}
	writeJSON(w, http.StatusOK, viewRevokedAccessKid(record))
}

// accessIssuerRevoked refuses issuance when the configured signer was retired
// in this deployment. A store failure is treated as revoked: signing with a
// key whose status is unknown is the worse outcome.
func (s *server) accessIssuerRevoked() bool {
	if s.accessIssuer == nil || s.cfg.Accounts == nil {
		return false
	}
	revoked, err := s.cfg.Accounts.AccessKidRevoked(s.accessIssuer.KeyID())
	if err != nil {
		s.cfg.Logger.Error("read access key status", "kid", s.accessIssuer.KeyID(), "error", err)
		return true
	}
	return revoked
}
