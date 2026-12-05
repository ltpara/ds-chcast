// Package controlrole defines S04's strict three-state capability contract.
// Its result is a request bounded by hard limits, never an authentication or
// consent grant. Persistence, bindings and live revocation belong to callers.
package controlrole

import (
	"bytes"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"regexp"
	"sort"
)

type State string

const (
	Inherit        State = "inherit"
	Enable         State = "enable"
	Disable        State = "disable"
	MaxBytes             = 16 << 10
	MaxRoles             = 128
	MaxBindings          = 64
	MaxParentDepth       = 8
	// 0x0040 is reserved by the existing native permission protocol.
	KnownMask uint32 = 0x0000FFBF
)

var ErrInvalid = errors.New("invalid control role")
var validID = regexp.MustCompile(`^[A-Za-z0-9][A-Za-z0-9_.-]{0,63}$`)

type Definition struct {
	Key        string `json:"key"`
	Permission uint32 `json:"permission"`
}

var definitions = []Definition{
	{"input", 0x0001}, {"clipboard", 0x0002}, {"audio", 0x0004},
	{"file_transfer", 0x0008}, {"microphone", 0x0010}, {"privacy_mode", 0x0020},
	{"port_forward", 0x0080}, {"terminal", 0x0100}, {"record", 0x0200},
	{"camera", 0x0400}, {"restart", 0x0800}, {"block_input", 0x1000},
	{"os_login", 0x2000}, {"session_select", 0x4000}, {"remote_config", 0x8000},
}

func Catalog() []Definition { return append([]Definition(nil), definitions...) }

type Settings map[string]State

// UnmarshalJSON rejects ambiguity before a last-wins JSON decoder can erase
// duplicate keys. Unknown capability keys and states are authoring errors.
func (s *Settings) UnmarshalJSON(data []byte) error {
	if len(data) > MaxBytes {
		return fmt.Errorf("%w: settings too large", ErrInvalid)
	}
	decoder := json.NewDecoder(bytes.NewReader(data))
	open, err := decoder.Token()
	if err != nil || open != json.Delim('{') {
		return fmt.Errorf("%w: settings must be an object", ErrInvalid)
	}
	parsed := Settings{}
	for decoder.More() {
		token, err := decoder.Token()
		if err != nil {
			return fmt.Errorf("%w: %v", ErrInvalid, err)
		}
		key, ok := token.(string)
		if !ok {
			return fmt.Errorf("%w: capability key must be a string", ErrInvalid)
		}
		if _, exists := parsed[key]; exists {
			return fmt.Errorf("%w: duplicate capability %s", ErrInvalid, key)
		}
		var state State
		if err := decoder.Decode(&state); err != nil {
			return fmt.Errorf("%w: %s: %v", ErrInvalid, key, err)
		}
		parsed[key] = state
	}
	if _, err := decoder.Token(); err != nil {
		return fmt.Errorf("%w: %v", ErrInvalid, err)
	}
	var trailing any
	if err := decoder.Decode(&trailing); err != io.EOF {
		return fmt.Errorf("%w: trailing JSON", ErrInvalid)
	}
	validated, err := Normalize(parsed)
	if err != nil {
		return err
	}
	*s = validated
	return nil
}

func Normalize(settings Settings) (Settings, error) {
	if len(settings) > len(definitions) {
		return nil, fmt.Errorf("%w: too many capabilities", ErrInvalid)
	}
	known := map[string]bool{}
	for _, definition := range definitions {
		known[definition.Key] = true
	}
	out := Settings{}
	for key, state := range settings {
		if !known[key] {
			return nil, fmt.Errorf("%w: unknown capability %s", ErrInvalid, key)
		}
		if state != Inherit && state != Enable && state != Disable {
			return nil, fmt.Errorf("%w: unknown state for %s", ErrInvalid, key)
		}
		out[key] = state
	}
	return out, nil
}

type Role struct {
	ID string `json:"id"`
	// Revision identifies an incarnation/version, not merely a timestamp.
	Revision string   `json:"revision"`
	ParentID string   `json:"parent_id,omitempty"`
	Settings Settings `json:"settings"`
}

// Limits uses pointers for optional persisted account/device caps. A nil cap
// is absent; a non-nil zero cap denies every capability. Host and Consent are
// mandatory masks: their zero values fail closed.
type Limits struct {
	Account *uint32
	Device  *uint32
	Host    uint32
	Consent uint32
}

type Decision struct {
	Capability string   `json:"capability"`
	State      State    `json:"state"`
	Sources    []string `json:"sources"`
	Requested  bool     `json:"requested"`
	Allowed    bool     `json:"allowed"`
}

type Result struct {
	Requested   uint32     `json:"requested"`
	Permissions uint32     `json:"permissions"`
	Decisions   []Decision `json:"decisions"`
	// Digest correlates a deterministic role snapshot; it is not a signature
	// or evidence that the role/bindings have been authorized or applied.
	Digest string `json:"digest"`
}

// Resolve validates the complete supplied role graph, follows each bound root
// through its parent chain, and combines roots with disable taking priority.
// A child's explicit state replaces its parent's state within the same chain.
// All externally supplied roles and binding IDs must already be authenticated
// and loaded from one consistent database snapshot by the integration layer.
func Resolve(roles []Role, bindings []string, requested uint32, limits Limits) (Result, error) {
	if len(roles) > MaxRoles || len(bindings) > MaxBindings {
		return Result{}, fmt.Errorf("%w: graph limits exceeded", ErrInvalid)
	}
	if requested & ^KnownMask != 0 || limits.Host & ^KnownMask != 0 || limits.Consent & ^KnownMask != 0 {
		return Result{}, fmt.Errorf("%w: unknown permission bits", ErrInvalid)
	}
	byID := map[string]Role{}
	for _, role := range roles {
		if !validID.MatchString(role.ID) || len(role.Revision) == 0 || len(role.Revision) > 128 ||
			(role.ParentID != "" && !validID.MatchString(role.ParentID)) {
			return Result{}, fmt.Errorf("%w: role identity/revision", ErrInvalid)
		}
		if _, exists := byID[role.ID]; exists {
			return Result{}, fmt.Errorf("%w: duplicate role %s", ErrInvalid, role.ID)
		}
		settings, err := Normalize(role.Settings)
		if err != nil {
			return Result{}, err
		}
		role.Settings = settings
		byID[role.ID] = role
	}
	// Validate every supplied role, including currently unbound definitions,
	// so a malformed cycle cannot become effective only after another edit.
	for id := range byID {
		seen := map[string]bool{}
		for current, depth := id, 0; current != ""; depth++ {
			if depth >= MaxParentDepth {
				return Result{}, fmt.Errorf("%w: parent depth exceeded", ErrInvalid)
			}
			if seen[current] {
				return Result{}, fmt.Errorf("%w: inheritance cycle", ErrInvalid)
			}
			seen[current] = true
			role, found := byID[current]
			if !found {
				return Result{}, fmt.Errorf("%w: missing parent %s", ErrInvalid, current)
			}
			current = role.ParentID
		}
	}
	bound := append([]string(nil), bindings...)
	sort.Strings(bound)
	for index, id := range bound {
		if _, found := byID[id]; !found {
			return Result{}, fmt.Errorf("%w: unknown binding role %s", ErrInvalid, id)
		}
		if index > 0 && bound[index-1] == id {
			return Result{}, fmt.Errorf("%w: duplicate binding role %s", ErrInvalid, id)
		}
	}
	ceiling := limits.Host & limits.Consent
	for _, cap := range []*uint32{limits.Account, limits.Device} {
		if cap != nil {
			if *cap & ^KnownMask != 0 {
				return Result{}, fmt.Errorf("%w: unknown ceiling bits", ErrInvalid)
			}
			ceiling &= *cap
		}
	}
	out := Result{Requested: requested, Decisions: []Decision{}}
	used := map[string]bool{}
	for _, definition := range definitions {
		state := Inherit
		sources := []string{}
		for _, root := range bound {
			chainState := Inherit
			source := ""
			for current := root; current != ""; current = byID[current].ParentID {
				used[current] = true
				candidate := byID[current].Settings[definition.Key]
				if source == "" && (candidate == Disable || candidate == Enable) {
					chainState, source = candidate, current
				}
			}
			if chainState == Disable {
				if state != Disable {
					sources = nil
				}
				state = Disable
				sources = append(sources, root+":"+source)
			} else if chainState == Enable && state != Disable {
				state = Enable
				sources = append(sources, root+":"+source)
			}
		}
		switch state {
		case Disable:
			out.Requested &^= definition.Permission
		case Enable:
			out.Requested |= definition.Permission
		}
		out.Decisions = append(out.Decisions, Decision{Capability: definition.Key, State: state, Sources: sources})
	}
	out.Permissions = out.Requested & ceiling
	// Existing native operations require input for OS login and blocking
	// physical input. The derived mask must not claim those actions work after
	// input has been disabled by a role or a hard ceiling.
	if out.Permissions&0x0001 == 0 {
		out.Permissions &^= 0x1000 | 0x2000
	}
	for index, definition := range definitions {
		out.Decisions[index].Requested = out.Requested&definition.Permission != 0
		out.Decisions[index].Allowed = out.Permissions&definition.Permission != 0
	}
	canonicalRoles := []Role{}
	for id := range used {
		canonicalRoles = append(canonicalRoles, byID[id])
	}
	sort.Slice(canonicalRoles, func(i, j int) bool { return canonicalRoles[i].ID < canonicalRoles[j].ID })
	canonical, err := json.Marshal(struct {
		Domain   string   `json:"domain"`
		Bindings []string `json:"bindings"`
		Roles    []Role   `json:"roles"`
	}{"chast-control-role-snapshot-v1", bound, canonicalRoles})
	if err != nil {
		return Result{}, err
	}
	digest := sha256.Sum256(canonical)
	out.Digest = hex.EncodeToString(digest[:])
	return out, nil
}
