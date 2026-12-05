// Package account stores user accounts, access tokens and per-user address
// books. It mirrors the role of hbbs's users/peers tables: a viewer signs in
// once and sees the same saved peers on every machine.
package account

import (
	"crypto/hmac"
	"crypto/rand"
	"crypto/sha256"
	"crypto/subtle"
	"database/sql"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"sync"
	"time"

	_ "modernc.org/sqlite"

	"github.com/ltpara/ds-chcast/server/internal/dbmetric"
	"github.com/ltpara/ds-chcast/server/internal/registry"
	"github.com/ltpara/ds-chcast/server/internal/schemamig"
)

const (
	// TokenTTL is the lifetime of a viewer session: the refresh token may be
	// rotated for this long after the last use, and revocation is explicit
	// through logout, a password change or a used refresh token replay.
	TokenTTL = 720 * time.Hour
	// AccessTokenTTL keeps the bearer token short so a copied token ages out
	// quickly; viewers renew it with the refresh token without a password.
	AccessTokenTTL = 30 * time.Minute
	// RefreshReuseGrace keeps a just-rotated refresh token usable while its
	// replacement is still unused. A viewer that lost the rotation response
	// retries with the old token on its next tick; without the window that
	// retry would look like a replay and revoke the whole session. Only one
	// such retry is allowed per session.
	RefreshReuseGrace = 2 * time.Minute
	// SessionOnlineWindow is the recent-activity window used by the session
	// directory. It is not a persistent connection state: an authenticated
	// request refreshes last_seen_at, and a quiet session becomes offline while
	// its refresh token remains usable.
	SessionOnlineWindow = 5 * time.Minute

	sessionTouchInterval = time.Minute

	maxName           = 128
	maxTag            = 32
	maxTags           = 16
	maxNote           = 512
	maxDeviceID       = 64
	maxDeviceName     = 128
	sessionIDBytes    = 12
	tokenBytes        = 32
	recoveryCodeCount = 10
	recoveryCodeBytes = 10
	recoveryCodeGroup = 4
	saltBytes         = 16
	passwordKeyBytes  = 32
	passwordIteration = 210_000
)

var (
	ErrInvalidCredentials = errors.New("invalid credentials")
	ErrInvalidToken       = errors.New("invalid account token")
	ErrRefreshReused      = errors.New("refresh token was already used")
	ErrInvalidDeviceName  = errors.New("device name is required")
	ErrUserExists         = errors.New("user already exists")
	ErrUnknownUser        = errors.New("unknown user")
	ErrInvalidUsername    = errors.New("username must match [A-Za-z0-9][A-Za-z0-9_.@-]{0,63}")
	ErrWeakPassword       = errors.New("password must be 8..128 bytes")
	ErrInvalidPeerID      = errors.New("invalid peer id")
	ErrInvalidPeerBatch   = errors.New("address book peer batch must contain 1 to 200 unique entries")
	ErrInvalidGroupID     = errors.New("invalid address book group id")
	ErrInvalidGroupName   = errors.New("address book group name is required")
	ErrUnknownGroup       = errors.New("unknown address book group")
	ErrUnknownPeer        = errors.New("unknown address book peer")
	ErrGroupCycle         = errors.New("address book group cannot contain itself")
	ErrGroupDepth         = errors.New("address book group nesting is too deep")
	ErrInvalidPosition    = errors.New("address book position must not be negative")
	ErrPeerConflict       = errors.New("address book peer changed elsewhere")
	ErrGroupConflict      = errors.New("address book group changed elsewhere")
	ErrSelfShare          = errors.New("cannot share an address book with yourself")
	ErrUnknownShare       = errors.New("address book is not shared")
	ErrInvalidPermission  = errors.New("permission must be read, write or control")
	ErrPermissionDenied   = errors.New("address book permission is insufficient")
	ErrInvalidShareTarget = errors.New("share target must be a group or everyone")
	ErrShareTargetMember  = errors.New("only a group member may share an address book with that group")

	ErrTwoFactorRequired    = errors.New("two-factor code required")
	ErrInvalidTwoFactorCode = errors.New("two-factor code was not accepted")
	ErrTwoFactorEnabled     = errors.New("two-factor is already enabled")
	ErrTwoFactorNotStarted  = errors.New("two-factor enrollment has not started")
	ErrTwoFactorNotEnabled  = errors.New("two-factor is not enabled")
	ErrInvalidRole          = errors.New("role must be admin, operator, readonly or user")
	ErrInvalidUserSort      = errors.New("sort must be username, role, created_at, email or phone")
	ErrLastAdmin            = errors.New("at least one admin account must remain")
	ErrAccountBanned        = errors.New("account is banned")

	ErrInvalidEmail                  = errors.New("email address is not valid")
	ErrEmailTaken                    = errors.New("email address is already in use")
	ErrInvalidAccountInvitation      = errors.New("account invitation is invalid or expired")
	ErrNoRecoveryEmail               = errors.New("account has no recovery email")
	ErrInvalidResetToken             = errors.New("password reset token is invalid or expired")
	ErrEmailAlreadyVerified          = errors.New("account email is already verified")
	ErrInvalidEmailVerificationToken = errors.New("email verification token is invalid or expired")
	ErrInvalidPhone                  = errors.New("phone number must be 6..15 digits, optionally starting with +")
	ErrPhoneTaken                    = errors.New("phone number is already in use")
	ErrNoRecoveryPhone               = errors.New("account has no recovery phone")
	ErrInvalidResetCode              = errors.New("password reset code is invalid or expired")

	ErrOIDCAccountNotFound = errors.New("no account is linked to this identity provider subject")
	ErrInvalidOIDCIdentity = errors.New("identity provider issuer and subject are required")

	ErrLDAPAccountNotFound = errors.New("no account is available for this directory login")
	ErrLDAPNameTaken       = errors.New("directory login name belongs to a local account")
)

// Shared address-book permissions, weakest first. Read may list the book,
// write may add/edit/delete its entries and control may also manage its grants.
const (
	PermissionRead    = "read"
	PermissionWrite   = "write"
	PermissionControl = "control"
)

var usernamePattern = regexp.MustCompile(`^[A-Za-z0-9][A-Za-z0-9_.@-]{0,63}$`)

// isUniqueViolation matches SQLite's "UNIQUE constraint failed" and
// PostgreSQL's "duplicate key value violates unique constraint" errors without
// depending on a driver-specific error type.
func isUniqueViolation(err error) bool {
	if err == nil {
		return false
	}
	msg := err.Error()
	return strings.Contains(msg, "UNIQUE") ||
		strings.Contains(msg, "duplicate key value violates unique constraint") ||
		strings.Contains(msg, "PRIMARY KEY")
}

type User struct {
	ID        string    `json:"id"`
	Username  string    `json:"username"`
	Role      string    `json:"role"`
	CreatedAt time.Time `json:"created_at"`
	// Email is the optional self-service recovery address. It is never used
	// for login and is unique across accounts when set.
	Email string `json:"email,omitempty"`
	// Phone is the optional SMS recovery number, normalized to digits. It is
	// never used for login and is unique across accounts when set.
	Phone string `json:"phone,omitempty"`
	// Banned blocks password login and refresh until an operator lifts it.
	Banned bool `json:"banned,omitempty"`
}

// Account roles. Admin may manage accounts and read server-wide audit data;
// operator may read the console and change device labels, leases and identity
// bindings; readonly may only read the console; user owns just its own address
// book and sessions and has no console access. The first account created on a
// fresh server is the admin, so a self-hosted deployment always has one.
const (
	RoleAdmin    = "admin"
	RoleOperator = "operator"
	RoleReadonly = "readonly"
	RoleUser     = "user"
)

// ValidRole reports whether role names an account role.
func ValidRole(role string) bool {
	switch role {
	case RoleAdmin, RoleOperator, RoleReadonly, RoleUser:
		return true
	}
	return false
}

// Account directory sort keys. The values are also the HTTP query values.
const (
	UserSortUsername  = "username"
	UserSortRole      = "role"
	UserSortCreatedAt = "created_at"
	UserSortEmail     = "email"
	UserSortPhone     = "phone"
)

// ValidUserSort reports whether value names an account directory sort key.
func ValidUserSort(value string) bool {
	switch value {
	case UserSortUsername, UserSortRole, UserSortCreatedAt, UserSortEmail, UserSortPhone:
		return true
	}
	return false
}

// UserListOptions describes an account directory query. Query is a literal,
// case-insensitive substring matched against username, email and phone.
// Email and Phone are separate optional contact filters used by automation.
// Empty contact values sort after populated ones.
type UserListOptions struct {
	Query  string
	Email  string
	Phone  string
	Role   string
	Sort   string
	Desc   bool
	Limit  int
	Offset int
}

// Session describes one live login. The ID is random and reveals nothing
// about the bearer token, so a viewer can revoke another device without ever
// seeing its secret.
type Session struct {
	ID         string    `json:"id"`
	DeviceID   string    `json:"device_id,omitempty"`
	DeviceName string    `json:"device_name,omitempty"`
	CreatedAt  time.Time `json:"created_at"`
	ExpiresAt  time.Time `json:"expires_at"`
	LastSeenAt time.Time `json:"last_seen_at"`
	Online     bool      `json:"online"`
	Current    bool      `json:"current"`
	// LoginIP and Location describe where the session signed in. Location is
	// empty without a GeoIP table or outside its coverage.
	LoginIP  string `json:"login_ip,omitempty"`
	Location string `json:"location,omitempty"`
}

type Peer struct {
	ID        string    `json:"id"`
	Name      string    `json:"name,omitempty"`
	Tags      []string  `json:"tags,omitempty"`
	GroupID   string    `json:"group_id,omitempty"`
	UpdatedAt time.Time `json:"updated_at"`
	// Note is the owner's free-text reminder for this entry. It is stored and
	// synced as plain text like the name, so it must not hold credentials.
	Note string `json:"note,omitempty"`
	// Position orders peers inside their group; clients use it for manual
	// ordering. Equal positions fall back to peer id order.
	Position int64 `json:"position,omitempty"`
	// Revision is the per-user sequence number of the last write. Clients
	// pass the newest revision they have seen back through Snapshot to fetch
	// only later changes, including deletion tombstones.
	Revision int64 `json:"revision,omitempty"`
	// Deleted marks a tombstone. Peers never returns them; Snapshot does so
	// an offline viewer can learn about deletions it missed. A tombstone keeps
	// the last name, tags, note and group for the trash; Trash lists them and
	// RestorePeer revives the row.
	Deleted bool `json:"deleted,omitempty"`
}

// Group organizes peers inside one account's address book. Groups share the
// owner's revision stream with peers so a single cursor covers both. A group
// may nest under another live group of the same user; Position orders
// siblings, with the parent link carrying the tree shape.
type Group struct {
	ID        string    `json:"id"`
	Name      string    `json:"name,omitempty"`
	ParentID  string    `json:"parent_id,omitempty"`
	UpdatedAt time.Time `json:"updated_at"`
	Position  int64     `json:"position,omitempty"`
	Revision  int64     `json:"revision,omitempty"`
	Deleted   bool      `json:"deleted,omitempty"`
}

// maxGroupDepth caps nesting so a chain of ancestors always fits one screen
// and cycle checks stay bounded even on damaged data.
const maxGroupDepth = 8

// MaxAddressBookMoveBatch bounds one atomic address-book group move. The same
// limit is shared by the HTTP endpoint and viewer client.
const MaxAddressBookMoveBatch = 200

// Snapshot is a complete alive address book plus the changes after the
// caller's last seen revision. Peers is always authoritative for the current
// state, while Changes carries tombstones that Peers omits.
type Snapshot struct {
	Revision     int64   `json:"revision"`
	Peers        []Peer  `json:"peers"`
	Changes      []Peer  `json:"changes"`
	Groups       []Group `json:"groups"`
	GroupChanges []Group `json:"group_changes"`
}

// Grant names a user who may access the owner's address book at Permission.
// GroupID scopes the grant to one group; an empty value means the whole book.
type Grant struct {
	Username   string    `json:"username"`
	Permission string    `json:"permission"`
	GroupID    string    `json:"group_id,omitempty"`
	CreatedAt  time.Time `json:"created_at"`
	// TargetKind is empty for a grant addressed to one user. "group" and
	// "everyone" grants live in address_book_target_grants; Username stays
	// empty for them and TargetName carries the display label.
	TargetKind string `json:"target_kind,omitempty"`
	TargetID   string `json:"target_id,omitempty"`
	TargetName string `json:"target_name,omitempty"`
}

// RevokedTargetGrant describes one group or everyone grant removed by an
// unshare operation or a cascading group deletion. The API records one audit
// event per value so a bulk deletion cannot hide which books and scopes lost
// access. OwnerUsername is included because deleting an account group can
// revoke grants from several owners in one transaction.
type RevokedTargetGrant struct {
	OwnerUsername string
	TargetKind    string
	TargetID      string
	TargetName    string
	Permission    string
	GroupID       string
	GroupName     string
}

// Address-book share targets. Direct user grants keep using
// address_book_grants; only these two kinds are stored in the target table.
const (
	ShareTargetGroup    = "group"
	ShareTargetEveryone = "everyone"
)

// SharedScope is one grant the signed-in grantee holds on another account's
// book. A whole-book grant appears with an empty GroupID.
type SharedScope struct {
	GroupID    string `json:"group_id,omitempty"`
	Permission string `json:"permission"`
}

// SharedBook is another user's address book as seen by a grantee. Revision
// lets the viewer show how fresh the snapshot is, but shared books are fetched
// whole rather than through the owner's incremental cursor. Peers and Groups
// only contain what the grants expose.
type SharedBook struct {
	Owner      string        `json:"owner"`
	Permission string        `json:"permission"`
	Revision   int64         `json:"revision"`
	Peers      []Peer        `json:"peers"`
	Groups     []Group       `json:"groups,omitempty"`
	Scopes     []SharedScope `json:"scopes,omitempty"`
}

// Store keeps accounts in the same SQLite file as the peer registry. A single
// connection serialises writes and the WAL journal lets registry traffic keep
// reading while a login or address-book write is in flight. PostgreSQL is an
// alternative backend for deployments that need more than one server process;
// the SQL is shared and the driver rewrites placeholders and SQLite idioms.
type Store struct {
	path         string
	db           *sql.DB
	dialect      dialect
	mu           sync.Mutex
	now          func() time.Time
	tokenTTL     time.Duration
	accessTTL    time.Duration
	refreshGrace time.Duration

	// policyClean remembers devices whose assignment was already proven
	// unchanged at policyGen, so registration renewals do not re-resolve an
	// unchanged policy against SQLite. Nil on PostgreSQL: another process can
	// write the assignment tables, so only SQLite's single writer keeps the
	// in-memory generation exact.
	policyGen   uint64
	policyClean map[string]uint64

	// controlPolicy tracks whether this process has a current host role-policy
	// materialization and which listeners hear about changed host serials.
	controlPolicy controlPolicyState
}

type dialect int

const (
	dialectSQLite dialect = iota
	dialectPostgres
)

func Open(path string) (*Store, error) {
	if path == "" {
		return nil, errors.New("account store path is empty")
	}
	dir := filepath.Dir(path)
	if err := os.MkdirAll(dir, 0o700); err != nil {
		return nil, fmt.Errorf("account directory %s: %w", dir, err)
	}
	db, err := dbmetric.OpenSQLite("account", path)
	if err != nil {
		return nil, fmt.Errorf("open account store %s: %w", path, err)
	}
	db.SetMaxOpenConns(1)
	for _, pragma := range []string{
		"PRAGMA busy_timeout=5000",
		"PRAGMA synchronous=NORMAL",
		"PRAGMA foreign_keys=ON",
	} {
		if _, err := db.Exec(pragma); err != nil {
			db.Close()
			return nil, fmt.Errorf("account store %s: %s: %w", path, pragma, err)
		}
	}
	if err := enableWAL(db); err != nil {
		db.Close()
		return nil, fmt.Errorf("account store %s: PRAGMA journal_mode=WAL: %w", path, err)
	}
	if _, err := schemamig.Run(db, "schema_migrations", accountMigrations); err != nil {
		db.Close()
		return nil, fmt.Errorf("account store %s: %w", path, err)
	}
	return &Store{
		path:         path,
		db:           db,
		dialect:      dialectSQLite,
		now:          time.Now,
		tokenTTL:     TokenTTL,
		accessTTL:    AccessTokenTTL,
		refreshGrace: RefreshReuseGrace,
		policyClean:  make(map[string]uint64),
	}, nil
}

// OpenPostgres opens the account store in a PostgreSQL database. The pool is
// not capped at one connection; row-level serialisation is left to the
// database instead of the SQLite write lock.
func OpenPostgres(dsn string) (*Store, error) {
	if strings.TrimSpace(dsn) == "" {
		return nil, errors.New("account PostgreSQL DSN is empty")
	}
	db, err := dbmetric.OpenPostgres("account", dsn)
	if err != nil {
		return nil, fmt.Errorf("open account store: %w", err)
	}
	if err := db.Ping(); err != nil {
		db.Close()
		return nil, fmt.Errorf("connect account store: %w", err)
	}
	if _, err := schemamig.RunPostgres(db, "schema_migrations", accountPostgresMigrations); err != nil {
		db.Close()
		return nil, fmt.Errorf("account store: %w", err)
	}
	return &Store{
		path:         "postgres",
		db:           db,
		dialect:      dialectPostgres,
		now:          time.Now,
		tokenTTL:     TokenTTL,
		accessTTL:    AccessTokenTTL,
		refreshGrace: RefreshReuseGrace,
	}, nil
}

func (s *Store) Close() error { return s.db.Close() }

// backfillAdminRole promotes the earliest account when an upgrade from a
// database without roles would otherwise leave the server with no admin.
func backfillAdminRole(db *sql.DB) error {
	var admins int
	if err := db.QueryRow(`SELECT COUNT(*) FROM users WHERE role = ?`, RoleAdmin).Scan(&admins); err != nil {
		return err
	}
	if admins > 0 {
		return nil
	}
	_, err := db.Exec(
		`UPDATE users SET role = ? WHERE id = (
			SELECT id FROM users ORDER BY created_at, id LIMIT 1)`,
		RoleAdmin,
	)
	return err
}

// enableWAL retries while another instance is switching a fresh database to
// WAL; SQLite returns SQLITE_BUSY for the mode change without invoking the
// busy handler, so a simultaneous cold start needs an explicit wait.
func enableWAL(db *sql.DB) error {
	var err error
	for attempt := 0; attempt < 100; attempt++ {
		if _, err = db.Exec("PRAGMA journal_mode=WAL"); err == nil {
			return nil
		}
		if !strings.Contains(err.Error(), "SQLITE_BUSY") {
			return err
		}
		time.Sleep(50 * time.Millisecond)
	}
	return err
}

// ensureColumn upgrades databases created before revision tracking existed.
// Table and column names are internal constants, never user input.
func ensureColumn(db *sql.DB, table, column, ddl string) error {
	found, err := columnExists(db, table, column)
	if err != nil || found {
		return err
	}
	if _, err := db.Exec(`ALTER TABLE ` + table + ` ADD COLUMN ` + ddl); err != nil {
		// Another instance may have added the column between the check and the
		// ALTER; that is the same outcome as winning the race ourselves.
		if strings.Contains(err.Error(), "duplicate column name") {
			if exists, checkErr := columnExists(db, table, column); checkErr == nil && exists {
				return nil
			}
		}
		return err
	}
	return nil
}

func columnExists(db *sql.DB, table, column string) (bool, error) {
	rows, err := db.Query(`PRAGMA table_info(` + table + `)`)
	if err != nil {
		return false, err
	}
	defer rows.Close()
	for rows.Next() {
		var (
			cid     int
			name    string
			kind    string
			notNull int
			dflt    sql.NullString
			pk      int
		)
		if err := rows.Scan(&cid, &name, &kind, &notNull, &dflt, &pk); err != nil {
			return false, err
		}
		if name == column {
			return true, nil
		}
	}
	return false, rows.Err()
}

// migrateGrantScopes rebuilds address_book_grants so one owner/grantee pair
// can hold separate grants per group. The original primary key allowed only
// one row per pair, so adding a column is not enough. An empty group id keeps
// the old whole-book meaning.
func migrateGrantScopes(db *sql.DB) error {
	found, err := columnExists(db, "address_book_grants", "group_id")
	if err != nil || found {
		return err
	}
	tx, err := db.Begin()
	if err != nil {
		return err
	}
	defer tx.Rollback()
	// A concurrent instance may have completed the rebuild between the check
	// above and this transaction; in that case there is nothing left to do.
	rows, err := tx.Query(`PRAGMA table_info(address_book_grants)`)
	if err != nil {
		return err
	}
	for rows.Next() {
		var (
			cid     int
			name    string
			kind    string
			notNull int
			dflt    sql.NullString
			pk      int
		)
		if err := rows.Scan(&cid, &name, &kind, &notNull, &dflt, &pk); err != nil {
			rows.Close()
			return err
		}
		if name == "group_id" {
			rows.Close()
			return nil
		}
	}
	if err := rows.Err(); err != nil {
		rows.Close()
		return err
	}
	rows.Close()
	for _, statement := range []string{
		`DROP INDEX IF EXISTS address_book_grants_grantee`,
		`CREATE TABLE address_book_grants_scoped (
			owner_user_id   TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE,
			grantee_user_id TEXT NOT NULL REFERENCES users(id) ON DELETE CASCADE,
			group_id        TEXT NOT NULL DEFAULT '',
			permission      TEXT NOT NULL DEFAULT 'read',
			created_at      INTEGER NOT NULL,
			PRIMARY KEY (owner_user_id, grantee_user_id, group_id),
			CHECK (owner_user_id <> grantee_user_id)
		)`,
		`INSERT INTO address_book_grants_scoped
			(owner_user_id, grantee_user_id, group_id, permission, created_at)
		 SELECT owner_user_id, grantee_user_id, '', permission, created_at
		 FROM address_book_grants`,
		`DROP TABLE address_book_grants`,
		`ALTER TABLE address_book_grants_scoped RENAME TO address_book_grants`,
		`CREATE INDEX IF NOT EXISTS address_book_grants_grantee
			ON address_book_grants(grantee_user_id)`,
	} {
		if _, err := tx.Exec(statement); err != nil {
			return err
		}
	}
	return tx.Commit()
}

// backfillRevisions assigns every pre-migration row a revision. Without it a
// legacy row would look like revision zero and an incremental client could
// never tell it apart from history it already has.
func backfillRevisions(db *sql.DB) error {
	tx, err := db.Begin()
	if err != nil {
		return err
	}
	defer tx.Rollback()
	if _, err := tx.Exec(
		`UPDATE users SET book_revision = book_revision + 1
		 WHERE EXISTS (
			SELECT 1 FROM address_book
			WHERE address_book.user_id = users.id AND address_book.revision = 0
		 )`,
	); err != nil {
		return err
	}
	if _, err := tx.Exec(
		`UPDATE address_book
		 SET revision = (SELECT book_revision FROM users WHERE users.id = address_book.user_id)
		 WHERE revision = 0`,
	); err != nil {
		return err
	}
	return tx.Commit()
}

// backfillSessionIDs gives tokens created before session metadata existed a
// public id, so they appear in the session list and can be revoked. The rows
// are read before the transaction because the pool has one connection.
func backfillSessionIDs(db *sql.DB) error {
	rows, err := db.Query(`SELECT token_hash FROM user_tokens WHERE session_id = ''`)
	if err != nil {
		return err
	}
	var hashes []string
	for rows.Next() {
		var hash string
		if err := rows.Scan(&hash); err != nil {
			rows.Close()
			return err
		}
		hashes = append(hashes, hash)
	}
	if err := rows.Err(); err != nil {
		rows.Close()
		return err
	}
	rows.Close()
	if len(hashes) == 0 {
		return nil
	}
	tx, err := db.Begin()
	if err != nil {
		return err
	}
	defer tx.Rollback()
	for _, hash := range hashes {
		id, err := newRandomHex(sessionIDBytes)
		if err != nil {
			return err
		}
		if _, err := tx.Exec(`UPDATE user_tokens SET session_id = ? WHERE token_hash = ?`, id, hash); err != nil {
			return err
		}
	}
	return tx.Commit()
}

// SetClock lets tests advance token expiry without sleeping.
func (s *Store) SetClock(now func() time.Time) {
	s.mu.Lock()
	defer s.mu.Unlock()
	s.now = now
}

func (s *Store) CreateUser(username, password string) (User, error) {
	return s.CreateUserWithEmail(username, password, "")
}

// CreateUserWithEmail creates an account and its optional recovery address in
// one insert, so a duplicate address cannot leave a half-created account.
func (s *Store) CreateUserWithEmail(username, password, email string) (User, error) {
	return s.CreateUserWithRecovery(username, password, email, "")
}

// CreateUserWithRecovery creates an account with both optional recovery
// channels. A duplicate address or number rejects the whole insert.
func (s *Store) CreateUserWithRecovery(username, password, email, phone string) (User, error) {
	return s.createUser(username, password, email, phone, "")
}

// CreateUserWithRole creates an account with an explicit console role. The
// first account on a fresh server is always admin, so a self-hosted deployment
// always keeps one account that can manage the others.
func (s *Store) CreateUserWithRole(username, password, email, phone, role string) (User, error) {
	role = strings.TrimSpace(role)
	if role != "" && !ValidRole(role) {
		return User{}, ErrInvalidRole
	}
	return s.createUser(username, password, email, phone, role)
}

func (s *Store) createUser(username, password, email, phone, role string) (User, error) {
	username = strings.TrimSpace(username)
	if !usernamePattern.MatchString(username) {
		return User{}, ErrInvalidUsername
	}
	if err := validatePassword(password); err != nil {
		return User{}, err
	}
	email = strings.TrimSpace(email)
	if err := validateEmail(email); err != nil {
		return User{}, err
	}
	phone, err := normalizePhone(phone)
	if err != nil {
		return User{}, err
	}
	hash, err := hashPassword(password)
	if err != nil {
		return User{}, fmt.Errorf("hash password: %w", err)
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	var exists int
	err = s.db.QueryRow(`SELECT 1 FROM users WHERE username = ?`, username).Scan(&exists)
	if err == nil {
		return User{}, ErrUserExists
	}
	if !errors.Is(err, sql.ErrNoRows) {
		return User{}, fmt.Errorf("account store %s: look up user: %w", s.path, err)
	}
	id, err := newRandomHex(16)
	if err != nil {
		return User{}, err
	}
	created := s.now().UTC()
	if role == "" {
		role = RoleUser
	}
	var existing int
	if err := s.db.QueryRow(`SELECT COUNT(*) FROM users`).Scan(&existing); err != nil {
		return User{}, fmt.Errorf("account store %s: count users: %w", s.path, err)
	}
	if existing == 0 {
		role = RoleAdmin
	}
	if _, err := s.db.Exec(
		`INSERT INTO users (id, username, password_hash, created_at, role, email, phone) VALUES (?, ?, ?, ?, ?, ?, ?)`,
		id, username, hash, unixMillis(created), role, email, phone,
	); err != nil {
		if isUniqueViolation(err) {
			if strings.Contains(err.Error(), "phone") {
				return User{}, ErrPhoneTaken
			}
			if strings.Contains(err.Error(), "email") {
				return User{}, ErrEmailTaken
			}
			return User{}, ErrUserExists
		}
		return User{}, fmt.Errorf("account store %s: create user: %w", s.path, err)
	}
	return User{ID: id, Username: username, Role: role, CreatedAt: created, Email: email, Phone: phone}, nil
}

// SetPassword replaces the hash and revokes every existing token, so a
// compromised session cannot outlive the password reset.
func (s *Store) SetPassword(username, password string) error {
	username = strings.TrimSpace(username)
	if err := validatePassword(password); err != nil {
		return err
	}
	hash, err := hashPassword(password)
	if err != nil {
		return fmt.Errorf("hash password: %w", err)
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	tx, err := s.db.Begin()
	if err != nil {
		return fmt.Errorf("account store %s: begin password update: %w", s.path, err)
	}
	defer tx.Rollback()
	res, err := tx.Exec(`UPDATE users SET password_hash = ? WHERE username = ?`, hash, username)
	if err != nil {
		return fmt.Errorf("account store %s: update password: %w", s.path, err)
	}
	affected, err := res.RowsAffected()
	if err != nil {
		return err
	}
	if affected == 0 {
		return ErrUnknownUser
	}
	if _, err := tx.Exec(
		`DELETE FROM user_tokens WHERE user_id = (SELECT id FROM users WHERE username = ?)`,
		username,
	); err != nil {
		return fmt.Errorf("account store %s: revoke tokens: %w", s.path, err)
	}
	if _, err := tx.Exec(
		`DELETE FROM refresh_tokens WHERE user_id = (SELECT id FROM users WHERE username = ?)`,
		username,
	); err != nil {
		return fmt.Errorf("account store %s: revoke refresh tokens: %w", s.path, err)
	}
	if err := tx.Commit(); err != nil {
		return fmt.Errorf("account store %s: commit password update: %w", s.path, err)
	}
	return nil
}

// ChangePassword verifies the caller's current password and replaces it,
// revoking every other session while keeping the caller signed in. Other
// devices must log in again with the new password.
func (s *Store) ChangePassword(userID, currentToken, currentPassword, newPassword string) error {
	if err := validatePassword(newPassword); err != nil {
		return err
	}
	hash, err := hashPassword(newPassword)
	if err != nil {
		return fmt.Errorf("hash password: %w", err)
	}
	current := tokenHash(strings.TrimSpace(currentToken))
	s.mu.Lock()
	defer s.mu.Unlock()
	var stored string
	err = s.db.QueryRow(
		`SELECT password_hash FROM users WHERE id = ?`,
		userID,
	).Scan(&stored)
	if errors.Is(err, sql.ErrNoRows) {
		return ErrUnknownUser
	}
	if err != nil {
		return fmt.Errorf("account store %s: change password lookup: %w", s.path, err)
	}
	ok, err := verifyPassword(stored, currentPassword)
	if err != nil || !ok {
		return ErrInvalidCredentials
	}
	tx, err := s.db.Begin()
	if err != nil {
		return fmt.Errorf("account store %s: begin password change: %w", s.path, err)
	}
	defer tx.Rollback()
	if _, err := tx.Exec(`UPDATE users SET password_hash = ? WHERE id = ?`, hash, userID); err != nil {
		return fmt.Errorf("account store %s: update password: %w", s.path, err)
	}
	if current != "" {
		_, err = tx.Exec(
			`DELETE FROM user_tokens WHERE user_id = ? AND token_hash <> ?`,
			userID, current,
		)
	} else {
		_, err = tx.Exec(`DELETE FROM user_tokens WHERE user_id = ?`, userID)
	}
	if err != nil {
		return fmt.Errorf("account store %s: revoke other sessions: %w", s.path, err)
	}
	if _, err := tx.Exec(
		`DELETE FROM refresh_tokens WHERE user_id = ?
		 AND session_id NOT IN (SELECT session_id FROM user_tokens WHERE user_id = ?)`,
		userID, userID,
	); err != nil {
		return fmt.Errorf("account store %s: revoke other refresh tokens: %w", s.path, err)
	}
	if _, err := tx.Exec(`DELETE FROM login_sms_codes WHERE user_id = ?`, userID); err != nil {
		return fmt.Errorf("account store %s: drop login SMS code: %w", s.path, err)
	}
	if _, err := tx.Exec(`DELETE FROM login_email_codes WHERE user_id = ?`, userID); err != nil {
		return fmt.Errorf("account store %s: drop login email code: %w", s.path, err)
	}
	if err := tx.Commit(); err != nil {
		return fmt.Errorf("account store %s: commit password change: %w", s.path, err)
	}
	return nil
}

func (s *Store) DeleteUser(username string) error {
	username = strings.TrimSpace(username)
	s.mu.Lock()
	defer s.mu.Unlock()
	tx, err := s.beginControlRoleMutation()
	if err != nil {
		return fmt.Errorf("account store %s: begin delete user: %w", s.path, err)
	}
	defer tx.Rollback()
	var userID string
	if err := tx.QueryRow(`SELECT id FROM users WHERE username=?`, username).Scan(&userID); err != nil {
		if errors.Is(err, sql.ErrNoRows) {
			return ErrUnknownUser
		}
		return err
	}
	if err := renewControlRoleSubjectEpochsTx(tx, userID); err != nil {
		return err
	}
	res, err := tx.Exec(`DELETE FROM users WHERE username = ?`, username)
	if err != nil {
		return fmt.Errorf("account store %s: delete user: %w", s.path, err)
	}
	affected, err := res.RowsAffected()
	if err != nil {
		return err
	}
	if affected == 0 {
		return ErrUnknownUser
	}
	if err := ensureLastManagementAdmin(tx); err != nil {
		return err
	}
	if err := s.commitNarrowingControlRoleMutation(tx, "deletion of "+username); err != nil {
		return fmt.Errorf("account store %s: commit delete user: %w", s.path, err)
	}
	return nil
}

func (s *Store) ListUsers() ([]User, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	rows, err := s.db.Query(`SELECT id, username, role, created_at, banned, email, phone FROM users ORDER BY username`)
	if err != nil {
		return nil, fmt.Errorf("account store %s: list users: %w", s.path, err)
	}
	defer rows.Close()
	var out []User
	for rows.Next() {
		var (
			user    User
			created int64
			banned  bool
		)
		if err := rows.Scan(&user.ID, &user.Username, &user.Role, &created, &banned, &user.Email, &user.Phone); err != nil {
			return nil, err
		}
		user.CreatedAt = timeFromMillis(created)
		user.Banned = banned
		out = append(out, user)
	}
	return out, rows.Err()
}

// ListUsersPage filters and sorts the account list. A limit <= 0 returns every
// match, which preserves the older whole-table listing. The second result is
// the total row count under the same filters.
func (s *Store) ListUsersPage(opts UserListOptions) ([]User, int, error) {
	query := strings.ToLower(strings.TrimSpace(opts.Query))
	email := strings.ToLower(strings.TrimSpace(opts.Email))
	phone := normalizePhoneSearch(opts.Phone)
	role := strings.TrimSpace(opts.Role)
	sortBy := strings.ToLower(strings.TrimSpace(opts.Sort))
	if sortBy == "" {
		sortBy = UserSortUsername
	}
	if !ValidUserSort(sortBy) {
		return nil, 0, ErrInvalidUserSort
	}
	clauses := make([]string, 0, 3)
	args := make([]any, 0, 7)
	if query != "" {
		pattern := "%" + likeEscape(query) + "%"
		phonePattern := "%" + likeEscape(normalizePhoneSearch(query)) + "%"
		clauses = append(clauses,
			`(LOWER(username) LIKE ? ESCAPE '\' OR LOWER(COALESCE(email, '')) LIKE ? ESCAPE '\' OR COALESCE(phone, '') LIKE ? ESCAPE '\' OR COALESCE(phone, '') LIKE ? ESCAPE '\')`,
		)
		args = append(args, pattern, pattern, pattern, phonePattern)
	}
	if email != "" {
		clauses = append(clauses, `LOWER(COALESCE(email, '')) LIKE ? ESCAPE '\'`)
		args = append(args, "%"+likeEscape(email)+"%")
	}
	if phone != "" {
		clauses = append(clauses, `COALESCE(phone, '') LIKE ? ESCAPE '\'`)
		args = append(args, "%"+likeEscape(phone)+"%")
	}
	if role != "" {
		if !ValidRole(role) {
			return nil, 0, ErrInvalidRole
		}
		clauses = append(clauses, "role = ?")
		args = append(args, role)
	}
	where := ""
	if len(clauses) > 0 {
		where = " WHERE " + strings.Join(clauses, " AND ")
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	var total int
	if err := s.db.QueryRow(`SELECT COUNT(*) FROM users`+where, args...).Scan(&total); err != nil {
		return nil, 0, fmt.Errorf("account store %s: count users: %w", s.path, err)
	}
	statement := `SELECT id, username, role, created_at, banned, email, phone FROM users` + where +
		` ORDER BY ` + userOrderBy(sortBy, opts.Desc)
	pageArgs := append([]any{}, args...)
	if opts.Limit > 0 {
		statement += ` LIMIT ? OFFSET ?`
		pageArgs = append(pageArgs, opts.Limit, opts.Offset)
	}
	rows, err := s.db.Query(statement, pageArgs...)
	if err != nil {
		return nil, 0, fmt.Errorf("account store %s: list users: %w", s.path, err)
	}
	defer rows.Close()
	var out []User
	for rows.Next() {
		var (
			user    User
			created int64
			banned  bool
		)
		if err := rows.Scan(&user.ID, &user.Username, &user.Role, &created, &banned, &user.Email, &user.Phone); err != nil {
			return nil, 0, err
		}
		user.CreatedAt = timeFromMillis(created)
		user.Banned = banned
		out = append(out, user)
	}
	return out, total, rows.Err()
}

// normalizePhoneSearch removes the separators accepted by SetPhone without
// imposing the minimum length of a stored number, so short fragments remain
// useful for directory filtering.
func normalizePhoneSearch(value string) string {
	value = strings.TrimSpace(value)
	if value == "" {
		return ""
	}
	var b strings.Builder
	for i, r := range value {
		switch {
		case r >= '0' && r <= '9':
			b.WriteRune(r)
		case r == '+' && i == 0:
		case r == ' ' || r == '-' || r == '(' || r == ')' || r == '.':
		default:
			return strings.ToLower(value)
		}
	}
	return b.String()
}

// userOrderBy returns SQL made only from fixed identifiers. Every key has a
// username/id tie-breaker so offset pagination cannot reorder equal values.
func userOrderBy(sortBy string, desc bool) string {
	direction := " ASC"
	if desc {
		direction = " DESC"
	}
	switch sortBy {
	case UserSortRole:
		return "role" + direction + ", LOWER(username) ASC, id ASC"
	case UserSortCreatedAt:
		return "created_at" + direction + ", LOWER(username) ASC, id ASC"
	case UserSortEmail:
		return "CASE WHEN COALESCE(email, '') = '' THEN 1 ELSE 0 END ASC, LOWER(COALESCE(email, ''))" +
			direction + ", LOWER(username) ASC, id ASC"
	case UserSortPhone:
		return "CASE WHEN COALESCE(phone, '') = '' THEN 1 ELSE 0 END ASC, COALESCE(phone, '')" +
			direction + ", LOWER(username) ASC, id ASC"
	default:
		return "LOWER(username)" + direction + ", id ASC"
	}
}

// likeEscape makes a user-supplied substring literal inside a LIKE pattern.
func likeEscape(value string) string {
	return strings.NewReplacer(`\`, `\\`, `%`, `\%`, `_`, `\_`).Replace(value)
}

func (s *Store) FindUser(username string) (User, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.findUserLocked(username)
}

// SetRole promotes or demotes an account. The last admin cannot be demoted,
// otherwise the deployment would lose every way to manage accounts.
func (s *Store) SetRole(username, role string) (User, error) {
	role = strings.TrimSpace(role)
	if !ValidRole(role) {
		return User{}, ErrInvalidRole
	}
	username = strings.TrimSpace(username)
	s.mu.Lock()
	defer s.mu.Unlock()
	tx, err := s.db.Begin()
	if err != nil {
		return User{}, fmt.Errorf("account store %s: begin set role: %w", s.path, err)
	}
	defer tx.Rollback()
	var (
		user    User
		created int64
		banned  bool
	)
	err = tx.QueryRow(
		`SELECT id, username, role, created_at, banned, email, phone FROM users WHERE username = ?`,
		username,
	).Scan(&user.ID, &user.Username, &user.Role, &created, &banned, &user.Email, &user.Phone)
	if errors.Is(err, sql.ErrNoRows) {
		return User{}, ErrUnknownUser
	}
	if err != nil {
		return User{}, fmt.Errorf("account store %s: find user: %w", s.path, err)
	}
	if user.Role == role {
		user.CreatedAt = timeFromMillis(created)
		user.Banned = banned
		return user, nil
	}
	if _, err := tx.Exec(`UPDATE users SET role = ? WHERE id = ?`, role, user.ID); err != nil {
		return User{}, fmt.Errorf("account store %s: set role: %w", s.path, err)
	}
	if err := ensureLastManagementAdmin(tx); err != nil {
		return User{}, err
	}
	if err := tx.Commit(); err != nil {
		return User{}, fmt.Errorf("account store %s: commit set role: %w", s.path, err)
	}
	user.Role = role
	user.CreatedAt = timeFromMillis(created)
	user.Banned = banned
	return user, nil
}

// SetBanned blocks or restores an account. Banning revokes every live session
// so the account loses access immediately, and the last usable admin cannot be
// banned so the deployment keeps a way to manage accounts.
func (s *Store) SetBanned(username string, banned bool) (User, error) {
	username = strings.TrimSpace(username)
	s.mu.Lock()
	defer s.mu.Unlock()
	tx, err := s.beginControlRoleMutation()
	if err != nil {
		return User{}, fmt.Errorf("account store %s: begin ban: %w", s.path, err)
	}
	defer tx.Rollback()
	var (
		user      User
		created   int64
		wasBanned bool
	)
	err = tx.QueryRow(
		`SELECT id, username, role, created_at, banned, email, phone FROM users WHERE username = ?`,
		username,
	).Scan(&user.ID, &user.Username, &user.Role, &created, &wasBanned, &user.Email, &user.Phone)
	if errors.Is(err, sql.ErrNoRows) {
		return User{}, ErrUnknownUser
	}
	if err != nil {
		return User{}, fmt.Errorf("account store %s: find user: %w", s.path, err)
	}
	if banned != wasBanned {
		if err := renewControlRoleSubjectEpochsTx(tx, user.ID); err != nil {
			return User{}, err
		}
	}
	if _, err := tx.Exec(`UPDATE users SET banned = ? WHERE id = ?`, banned, user.ID); err != nil {
		return User{}, fmt.Errorf("account store %s: set banned: %w", s.path, err)
	}
	if err := ensureLastManagementAdmin(tx); err != nil {
		return User{}, err
	}
	if banned {
		if _, err := tx.Exec(`DELETE FROM user_tokens WHERE user_id = ?`, user.ID); err != nil {
			return User{}, fmt.Errorf("account store %s: revoke tokens: %w", s.path, err)
		}
		if _, err := tx.Exec(`DELETE FROM refresh_tokens WHERE user_id = ?`, user.ID); err != nil {
			return User{}, fmt.Errorf("account store %s: revoke refresh tokens: %w", s.path, err)
		}
		if _, err := tx.Exec(`DELETE FROM login_sms_codes WHERE user_id = ?`, user.ID); err != nil {
			return User{}, fmt.Errorf("account store %s: drop login SMS code: %w", s.path, err)
		}
		if _, err := tx.Exec(`DELETE FROM login_email_codes WHERE user_id = ?`, user.ID); err != nil {
			return User{}, fmt.Errorf("account store %s: drop login email code: %w", s.path, err)
		}
		// Security keys stay registered so lifting the ban restores the account
		// as it was, but a pending assertion must not outlive the ban.
		if _, err := tx.Exec(`DELETE FROM webauthn_challenges WHERE user_id = ?`, user.ID); err != nil {
			return User{}, fmt.Errorf("account store %s: drop security key challenges: %w", s.path, err)
		}
	}
	// A ban only removes access, so a failed role-policy refresh is deferred
	// rather than blocking it. Lifting a ban widens access and fails closed.
	commit := s.commitControlRoleMutation
	if banned {
		commit = func(tx *sql.Tx) error { return s.commitNarrowingControlRoleMutation(tx, "ban of "+user.Username) }
	}
	if err := commit(tx); err != nil {
		return User{}, fmt.Errorf("account store %s: commit ban: %w", s.path, err)
	}
	user.Banned = banned
	user.CreatedAt = timeFromMillis(created)
	return user, nil
}

// Login verifies the password and issues a fresh bearer token. Unknown users
// still pay for a password verification so response timing does not reveal
// which usernames exist.
func (s *Store) Login(username, password string) (User, string, time.Time, error) {
	return s.LoginWithDevice(username, password, "", "")
}

// LoginWithDevice is Login plus the viewer's device label, shown by the
// account session list so a user can recognize and revoke other machines.
func (s *Store) LoginWithDevice(username, password, deviceID, deviceName string) (User, string, time.Time, error) {
	return s.LoginWithDeviceCode(username, password, deviceID, deviceName, "")
}

// LoginWithDeviceCode is LoginWithDevice plus the current TOTP code for
// accounts that enabled two-factor authentication. A missing code reports
// ErrTwoFactorRequired only after the password matched, so the extra step
// never reveals whether a username exists. Succeeding steps are remembered so
// the same code cannot be replayed by another login within its window.
func (s *Store) LoginWithDeviceCode(username, password, deviceID, deviceName, code string) (User, string, time.Time, error) {
	return s.LoginWithDeviceRecovery(username, password, deviceID, deviceName, code, "")
}

// LoginWithDeviceRecovery is LoginWithDeviceCode plus single-use recovery
// codes. A recovery code is accepted only when no TOTP code was supplied and
// is consumed in the same transaction that issues the token, so two concurrent
// logins cannot spend the same backup code. Wrong codes report
// ErrInvalidTwoFactorCode and are counted like a wrong TOTP code.
func (s *Store) LoginWithDeviceRecovery(username, password, deviceID, deviceName, code, recoveryCode string) (User, string, time.Time, error) {
	user, token, expires, _, _, err := s.LoginWithRefresh(
		username, password, deviceID, deviceName, code, recoveryCode)
	return user, token, expires, err
}

// LoginWithRefresh issues a short-lived access token plus a refresh token for
// the same session. RefreshSession rotates the pair without a password; the
// session lives until the refresh token expires or is revoked.
func (s *Store) LoginWithRefresh(username, password, deviceID, deviceName, code, recoveryCode string) (User, string, time.Time, string, time.Time, error) {
	return s.LoginWithRefreshSMS(username, password, deviceID, deviceName, code, recoveryCode, "")
}

// LoginWithRefreshSMS is LoginWithRefresh plus a single-use code delivered by
// SMS. See LoginWithRefreshFactors for the precedence between backup codes.
func (s *Store) LoginWithRefreshSMS(username, password, deviceID, deviceName, code, recoveryCode, smsCode string) (User, string, time.Time, string, time.Time, error) {
	return s.LoginWithRefreshFactors(username, password, deviceID, deviceName, code, recoveryCode, smsCode, "")
}

// LoginWithRefreshFactors is LoginWithRefresh plus the single-use codes
// delivered by SMS and by email. A TOTP code wins over a recovery code, then
// the SMS code, then the email code. The chosen backup code is deleted in the
// same transaction that issues the session, so a code can never sign in twice.
func (s *Store) LoginWithRefreshFactors(username, password, deviceID, deviceName, code, recoveryCode, smsCode, emailCode string) (User, string, time.Time, string, time.Time, error) {
	return s.LoginWithRefreshFactorsAndDevice(username, password, deviceID, deviceName,
		code, recoveryCode, smsCode, emailCode, LoginDeviceProof{})
}

// LoginWithRefreshFactorsAndDevice is LoginWithRefreshFactors plus proof that
// the caller holds the installation key associated with this device.
func (s *Store) LoginWithRefreshFactorsAndDevice(username, password, deviceID, deviceName, code, recoveryCode, smsCode, emailCode string, proof LoginDeviceProof) (User, string, time.Time, string, time.Time, error) {
	username = strings.TrimSpace(username)
	code = strings.TrimSpace(code)
	recoveryCode = normalizeRecoveryCode(recoveryCode)
	smsCode = strings.TrimSpace(smsCode)
	emailCode = strings.TrimSpace(emailCode)
	s.mu.Lock()
	var (
		user         User
		hash         string
		created      int64
		banned       bool
		totpSecret   string
		totpEnabled  bool
		totpLastStep int64
	)
	err := s.db.QueryRow(
		`SELECT id, username, role, password_hash, created_at, banned, email, phone,
		        totp_secret, totp_enabled, totp_last_step
		 FROM users WHERE username = ?`,
		username,
	).Scan(&user.ID, &user.Username, &user.Role, &hash, &created, &banned, &user.Email, &user.Phone,
		&totpSecret, &totpEnabled, &totpLastStep)
	s.mu.Unlock()
	if errors.Is(err, sql.ErrNoRows) {
		verifyDummy(password)
		return User{}, "", time.Time{}, "", time.Time{}, ErrInvalidCredentials
	}
	if err != nil {
		return User{}, "", time.Time{}, "", time.Time{}, fmt.Errorf("account store %s: login lookup: %w", s.path, err)
	}
	ok, err := verifyPassword(hash, password)
	if err != nil || !ok {
		return User{}, "", time.Time{}, "", time.Time{}, ErrInvalidCredentials
	}
	// The ban check follows the password check so a banned name cannot be
	// probed without its password.
	if banned {
		return User{}, "", time.Time{}, "", time.Time{}, ErrAccountBanned
	}
	if totpEnabled && code == "" && recoveryCode == "" && smsCode == "" && emailCode == "" {
		return User{}, "", time.Time{}, "", time.Time{}, ErrTwoFactorRequired
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	now := s.now().UTC()
	useRecovery := false
	useSMS := false
	useEmail := false
	if totpEnabled {
		switch {
		case code != "":
			step, matched := totpMatch(totpSecret, code, now)
			if !matched || step <= totpLastStep {
				return User{}, "", time.Time{}, "", time.Time{}, ErrInvalidTwoFactorCode
			}
			totpLastStep = step
		case recoveryCode != "":
			useRecovery = true
		case smsCode != "":
			matched, err := s.matchLoginSMSCodeLocked(user.ID, smsCode, now)
			if err != nil {
				return User{}, "", time.Time{}, "", time.Time{}, err
			}
			if !matched {
				return User{}, "", time.Time{}, "", time.Time{}, ErrInvalidTwoFactorCode
			}
			useSMS = true
		default:
			matched, err := s.matchLoginEmailCodeLocked(user.ID, emailCode, now)
			if err != nil {
				return User{}, "", time.Time{}, "", time.Time{}, err
			}
			if !matched {
				return User{}, "", time.Time{}, "", time.Time{}, ErrInvalidTwoFactorCode
			}
			useEmail = true
		}
	}
	token, err := newToken()
	if err != nil {
		return User{}, "", time.Time{}, "", time.Time{}, err
	}
	refresh, err := newToken()
	if err != nil {
		return User{}, "", time.Time{}, "", time.Time{}, err
	}
	sessionID, err := newRandomHex(sessionIDBytes)
	if err != nil {
		return User{}, "", time.Time{}, "", time.Time{}, err
	}
	deviceID = normalizeText(deviceID, maxDeviceID)
	deviceName = normalizeText(deviceName, maxDeviceName)
	accessExpires := now.Add(s.accessTTL)
	sessionExpires := now.Add(s.tokenTTL)
	if _, err := s.db.Exec(`DELETE FROM user_tokens WHERE expires_at <= ?`, unixMillis(now)); err != nil {
		return User{}, "", time.Time{}, "", time.Time{}, fmt.Errorf("account store %s: prune tokens: %w", s.path, err)
	}
	if _, err := s.db.Exec(`DELETE FROM refresh_tokens WHERE expires_at <= ?`, unixMillis(now)); err != nil {
		return User{}, "", time.Time{}, "", time.Time{}, fmt.Errorf("account store %s: prune refresh tokens: %w", s.path, err)
	}
	tx, err := s.db.Begin()
	if err != nil {
		return User{}, "", time.Time{}, "", time.Time{}, fmt.Errorf("account store %s: begin login: %w", s.path, err)
	}
	defer tx.Rollback()
	deviceID, err = s.loginDeviceProofTx(tx, user.ID, deviceName, deviceID, proof, now)
	if err != nil {
		return User{}, "", time.Time{}, "", time.Time{}, err
	}
	if useRecovery {
		res, err := tx.Exec(
			`UPDATE recovery_codes SET used_at = ?
			 WHERE user_id = ? AND code_hash = ? AND used_at = 0`,
			unixMillis(now), user.ID, recoveryCodeHash(recoveryCode),
		)
		if err != nil {
			return User{}, "", time.Time{}, "", time.Time{}, fmt.Errorf("account store %s: consume recovery code: %w", s.path, err)
		}
		if rows, err := res.RowsAffected(); err != nil {
			return User{}, "", time.Time{}, "", time.Time{}, fmt.Errorf("account store %s: consume recovery code: %w", s.path, err)
		} else if rows == 0 {
			return User{}, "", time.Time{}, "", time.Time{}, ErrInvalidTwoFactorCode
		}
	}
	if useSMS {
		res, err := tx.Exec(`DELETE FROM login_sms_codes WHERE user_id = ?`, user.ID)
		if err != nil {
			return User{}, "", time.Time{}, "", time.Time{}, fmt.Errorf("account store %s: spend login SMS code: %w", s.path, err)
		}
		if rows, err := res.RowsAffected(); err != nil {
			return User{}, "", time.Time{}, "", time.Time{}, fmt.Errorf("account store %s: spend login SMS code: %w", s.path, err)
		} else if rows == 0 {
			return User{}, "", time.Time{}, "", time.Time{}, ErrInvalidTwoFactorCode
		}
	}
	if useEmail {
		res, err := tx.Exec(`DELETE FROM login_email_codes WHERE user_id = ?`, user.ID)
		if err != nil {
			return User{}, "", time.Time{}, "", time.Time{}, fmt.Errorf("account store %s: spend login email code: %w", s.path, err)
		}
		if rows, err := res.RowsAffected(); err != nil {
			return User{}, "", time.Time{}, "", time.Time{}, fmt.Errorf("account store %s: spend login email code: %w", s.path, err)
		} else if rows == 0 {
			return User{}, "", time.Time{}, "", time.Time{}, ErrInvalidTwoFactorCode
		}
	}
	if totpEnabled && !useRecovery && !useSMS && !useEmail {
		res, err := tx.Exec(
			`UPDATE users SET totp_last_step = ? WHERE id = ? AND totp_last_step < ?`,
			totpLastStep, user.ID, totpLastStep,
		)
		if err != nil {
			return User{}, "", time.Time{}, "", time.Time{}, fmt.Errorf("account store %s: record two-factor step: %w", s.path, err)
		}
		if rows, err := res.RowsAffected(); err != nil {
			return User{}, "", time.Time{}, "", time.Time{}, fmt.Errorf("account store %s: record two-factor step: %w", s.path, err)
		} else if rows == 0 {
			return User{}, "", time.Time{}, "", time.Time{}, ErrInvalidTwoFactorCode
		}
	}
	if _, err := tx.Exec(
		`INSERT INTO user_tokens
			(token_hash, user_id, created_at, expires_at, access_expires_at,
			 session_id, device_id, device_name, login_at, last_seen_at)
		 VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)`,
		tokenHash(token), user.ID, unixMillis(now), unixMillis(sessionExpires),
		unixMillis(accessExpires), sessionID, deviceID, deviceName,
		unixMillis(now), unixMillis(now),
	); err != nil {
		return User{}, "", time.Time{}, "", time.Time{}, fmt.Errorf("account store %s: save token: %w", s.path, err)
	}
	if _, err := tx.Exec(
		`INSERT INTO refresh_tokens
			(token_hash, user_id, session_id, created_at, expires_at)
		 VALUES (?, ?, ?, ?, ?)`,
		tokenHash(refresh), user.ID, sessionID, unixMillis(now), unixMillis(sessionExpires),
	); err != nil {
		return User{}, "", time.Time{}, "", time.Time{}, fmt.Errorf("account store %s: save refresh token: %w", s.path, err)
	}
	if err := tx.Commit(); err != nil {
		return User{}, "", time.Time{}, "", time.Time{}, fmt.Errorf("account store %s: commit login: %w", s.path, err)
	}
	user.CreatedAt = timeFromMillis(created)
	return user, token, accessExpires, refresh, sessionExpires, nil
}

// TwoFactorEnabled reports whether logins for userID require a TOTP code.
func (s *Store) TwoFactorEnabled(userID string) (bool, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	var enabled bool
	err := s.db.QueryRow(`SELECT totp_enabled FROM users WHERE id = ?`, userID).Scan(&enabled)
	if errors.Is(err, sql.ErrNoRows) {
		return false, ErrUnknownUser
	}
	if err != nil {
		return false, fmt.Errorf("account store %s: read two-factor state: %w", s.path, err)
	}
	return enabled, nil
}

// StartTwoFactor creates a pending secret after verifying the account
// password, so a stolen access token cannot bind an attacker's authenticator.
// It is not required at login until EnableTwoFactor accepts a code from it. An
// account that already enabled 2FA must disable it (password plus a current
// code) or be reset by an operator.
func (s *Store) StartTwoFactor(userID, password string) (string, error) {
	secret, err := newTOTPSecret()
	if err != nil {
		return "", err
	}
	s.mu.Lock()
	var (
		hash    string
		enabled bool
	)
	err = s.db.QueryRow(`SELECT password_hash, totp_enabled FROM users WHERE id = ?`, userID).
		Scan(&hash, &enabled)
	s.mu.Unlock()
	if errors.Is(err, sql.ErrNoRows) {
		return "", ErrUnknownUser
	}
	if err != nil {
		return "", fmt.Errorf("account store %s: start two-factor: %w", s.path, err)
	}
	ok, err := verifyPassword(hash, password)
	if err != nil || !ok {
		return "", ErrInvalidCredentials
	}
	if enabled {
		return "", ErrTwoFactorEnabled
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	res, err := s.db.Exec(
		`UPDATE users SET totp_secret = ?, totp_enabled = 0, totp_last_step = 0
		 WHERE id = ? AND totp_enabled = 0`,
		secret, userID,
	)
	if err != nil {
		return "", fmt.Errorf("account store %s: save two-factor secret: %w", s.path, err)
	}
	if rows, err := res.RowsAffected(); err != nil {
		return "", err
	} else if rows == 0 {
		// A concurrent enable won the race; the caller must disable first.
		return "", ErrTwoFactorEnabled
	}
	return secret, nil
}

// EnableTwoFactor confirms a pending secret with the account password and a
// code from the caller's authenticator, then revokes every other session so a
// token stolen before enrollment cannot keep using the account. The matched
// step is recorded so the enrollment code cannot also be used for the next
// login.
func (s *Store) EnableTwoFactor(userID, currentToken, password, code string) error {
	s.mu.Lock()
	var (
		hash    string
		secret  string
		enabled bool
	)
	err := s.db.QueryRow(
		`SELECT password_hash, totp_secret, totp_enabled FROM users WHERE id = ?`, userID,
	).Scan(&hash, &secret, &enabled)
	s.mu.Unlock()
	if errors.Is(err, sql.ErrNoRows) {
		return ErrUnknownUser
	}
	if err != nil {
		return fmt.Errorf("account store %s: read two-factor secret: %w", s.path, err)
	}
	ok, err := verifyPassword(hash, password)
	if err != nil || !ok {
		return ErrInvalidCredentials
	}
	if secret == "" {
		return ErrTwoFactorNotStarted
	}
	if enabled {
		return nil
	}
	step, matched := totpMatch(secret, code, s.now().UTC())
	if !matched {
		return ErrInvalidTwoFactorCode
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	tx, err := s.db.Begin()
	if err != nil {
		return fmt.Errorf("account store %s: begin enable two-factor: %w", s.path, err)
	}
	defer tx.Rollback()
	// The secret must still be the one the code was verified against; a
	// concurrent restart of the enrollment would otherwise enable a secret
	// this caller never saw.
	res, err := tx.Exec(
		`UPDATE users SET totp_enabled = 1, totp_last_step = ? WHERE id = ? AND totp_secret = ?`,
		step, userID, secret,
	)
	if err != nil {
		return fmt.Errorf("account store %s: enable two-factor: %w", s.path, err)
	}
	if rows, err := res.RowsAffected(); err != nil {
		return err
	} else if rows == 0 {
		return ErrTwoFactorNotStarted
	}
	current := tokenHash(strings.TrimSpace(currentToken))
	if _, err := tx.Exec(
		`DELETE FROM refresh_tokens WHERE user_id = ?
		 AND session_id IN (SELECT session_id FROM user_tokens WHERE user_id = ? AND token_hash <> ?)`,
		userID, userID, current,
	); err != nil {
		return fmt.Errorf("account store %s: revoke other refresh tokens: %w", s.path, err)
	}
	if _, err := tx.Exec(
		`DELETE FROM user_tokens WHERE user_id = ? AND token_hash <> ?`,
		userID, current,
	); err != nil {
		return fmt.Errorf("account store %s: revoke other sessions: %w", s.path, err)
	}
	if err := tx.Commit(); err != nil {
		return fmt.Errorf("account store %s: commit enable two-factor: %w", s.path, err)
	}
	return nil
}

// DisableTwoFactor requires both the account password and a current code, so
// neither a stolen token nor a stolen password alone can remove the second
// factor.
func (s *Store) DisableTwoFactor(userID, password, code string) error {
	s.mu.Lock()
	var (
		hash    string
		secret  string
		enabled bool
		now     = s.now().UTC()
	)
	err := s.db.QueryRow(
		`SELECT password_hash, totp_secret, totp_enabled FROM users WHERE id = ?`, userID,
	).Scan(&hash, &secret, &enabled)
	s.mu.Unlock()
	if errors.Is(err, sql.ErrNoRows) {
		return ErrUnknownUser
	}
	if err != nil {
		return fmt.Errorf("account store %s: read two-factor state: %w", s.path, err)
	}
	ok, err := verifyPassword(hash, password)
	if err != nil || !ok {
		return ErrInvalidCredentials
	}
	if !enabled {
		return ErrTwoFactorNotEnabled
	}
	if _, matched := totpMatch(secret, code, now); !matched {
		return ErrInvalidTwoFactorCode
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	tx, err := s.db.Begin()
	if err != nil {
		return fmt.Errorf("account store %s: begin disable two-factor: %w", s.path, err)
	}
	defer tx.Rollback()
	if _, err := tx.Exec(
		`UPDATE users SET totp_secret = '', totp_enabled = 0, totp_last_step = 0 WHERE id = ?`,
		userID,
	); err != nil {
		return fmt.Errorf("account store %s: disable two-factor: %w", s.path, err)
	}
	// Backup codes are bound to the authenticator they were issued for, so a
	// later re-enrollment must not inherit codes from the old secret.
	if _, err := tx.Exec(`DELETE FROM recovery_codes WHERE user_id = ?`, userID); err != nil {
		return fmt.Errorf("account store %s: clear recovery codes: %w", s.path, err)
	}
	if _, err := tx.Exec(`DELETE FROM login_sms_codes WHERE user_id = ?`, userID); err != nil {
		return fmt.Errorf("account store %s: clear login SMS code: %w", s.path, err)
	}
	if _, err := tx.Exec(`DELETE FROM login_email_codes WHERE user_id = ?`, userID); err != nil {
		return fmt.Errorf("account store %s: clear login email code: %w", s.path, err)
	}
	if err := tx.Commit(); err != nil {
		return fmt.Errorf("account store %s: commit disable two-factor: %w", s.path, err)
	}
	return nil
}

// GenerateRecoveryCodes replaces every unused backup code with a fresh set and
// returns the plaintext once; only hashes are stored. The password and a
// current TOTP code are both required so neither a stolen session nor a stolen
// password alone can mint codes that bypass the second factor.
func (s *Store) GenerateRecoveryCodes(userID, password, code string) ([]string, error) {
	s.mu.Lock()
	var (
		hash    string
		secret  string
		enabled bool
	)
	err := s.db.QueryRow(
		`SELECT password_hash, totp_secret, totp_enabled FROM users WHERE id = ?`, userID,
	).Scan(&hash, &secret, &enabled)
	s.mu.Unlock()
	if errors.Is(err, sql.ErrNoRows) {
		return nil, ErrUnknownUser
	}
	if err != nil {
		return nil, fmt.Errorf("account store %s: read two-factor state: %w", s.path, err)
	}
	ok, err := verifyPassword(hash, password)
	if err != nil || !ok {
		return nil, ErrInvalidCredentials
	}
	if !enabled {
		return nil, ErrTwoFactorNotEnabled
	}
	if _, matched := totpMatch(secret, code, s.now().UTC()); !matched {
		return nil, ErrInvalidTwoFactorCode
	}
	codes := make([]string, 0, recoveryCodeCount)
	for i := 0; i < recoveryCodeCount; i++ {
		code, err := newRecoveryCode()
		if err != nil {
			return nil, err
		}
		codes = append(codes, code)
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	tx, err := s.db.Begin()
	if err != nil {
		return nil, fmt.Errorf("account store %s: begin recovery codes: %w", s.path, err)
	}
	defer tx.Rollback()
	if _, err := tx.Exec(`DELETE FROM recovery_codes WHERE user_id = ?`, userID); err != nil {
		return nil, fmt.Errorf("account store %s: replace recovery codes: %w", s.path, err)
	}
	now := unixMillis(s.now().UTC())
	for _, code := range codes {
		if _, err := tx.Exec(
			`INSERT INTO recovery_codes (user_id, code_hash, created_at) VALUES (?, ?, ?)`,
			userID, recoveryCodeHash(code), now,
		); err != nil {
			return nil, fmt.Errorf("account store %s: save recovery code: %w", s.path, err)
		}
	}
	if err := tx.Commit(); err != nil {
		return nil, fmt.Errorf("account store %s: commit recovery codes: %w", s.path, err)
	}
	return codes, nil
}

// RecoveryCodeCount reports how many unused backup codes remain.
func (s *Store) RecoveryCodeCount(userID string) (int, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	var count int
	if err := s.db.QueryRow(
		`SELECT COUNT(*) FROM recovery_codes WHERE user_id = ? AND used_at = 0`, userID,
	).Scan(&count); err != nil {
		return 0, fmt.Errorf("account store %s: count recovery codes: %w", s.path, err)
	}
	return count, nil
}

// ResetTwoFactor is the operator escape hatch for a lost authenticator. It
// clears the secret so the next login only needs the password.
func (s *Store) ResetTwoFactor(username string) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	res, err := s.db.Exec(
		`UPDATE users SET totp_secret = '', totp_enabled = 0, totp_last_step = 0 WHERE username = ?`,
		strings.TrimSpace(username),
	)
	if err != nil {
		return fmt.Errorf("account store %s: reset two-factor: %w", s.path, err)
	}
	if rows, err := res.RowsAffected(); err != nil {
		return fmt.Errorf("account store %s: reset two-factor: %w", s.path, err)
	} else if rows == 0 {
		return ErrUnknownUser
	}
	// A reset removes the authenticator the backup codes belonged to; keeping
	// them would let an old sheet of codes survive the next enrollment.
	if _, err := s.db.Exec(
		`DELETE FROM recovery_codes WHERE user_id = (SELECT id FROM users WHERE username = ?)`,
		strings.TrimSpace(username),
	); err != nil {
		return fmt.Errorf("account store %s: clear recovery codes: %w", s.path, err)
	}
	if _, err := s.db.Exec(
		`DELETE FROM login_sms_codes WHERE user_id = (SELECT id FROM users WHERE username = ?)`,
		strings.TrimSpace(username),
	); err != nil {
		return fmt.Errorf("account store %s: clear login SMS code: %w", s.path, err)
	}
	if _, err := s.db.Exec(
		`DELETE FROM login_email_codes WHERE user_id = (SELECT id FROM users WHERE username = ?)`,
		strings.TrimSpace(username),
	); err != nil {
		return fmt.Errorf("account store %s: clear login email code: %w", s.path, err)
	}
	// Security keys survive a TOTP reset on their own, so the operator reset is
	// the only escape hatch for a lost key and must remove them with the rest.
	if _, err := s.db.Exec(
		`DELETE FROM webauthn_credentials WHERE user_id = (SELECT id FROM users WHERE username = ?)`,
		strings.TrimSpace(username),
	); err != nil {
		return fmt.Errorf("account store %s: clear security keys: %w", s.path, err)
	}
	if _, err := s.db.Exec(
		`DELETE FROM webauthn_challenges WHERE user_id = (SELECT id FROM users WHERE username = ?)`,
		strings.TrimSpace(username),
	); err != nil {
		return fmt.Errorf("account store %s: clear security key challenges: %w", s.path, err)
	}
	return nil
}

func (s *Store) Authenticate(token string) (User, error) {
	token = strings.TrimSpace(token)
	if token == "" {
		return User{}, ErrInvalidToken
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	var (
		user    User
		created int64
		banned  bool
		expires int64
	)
	// access_expires_at is zero on rows issued before refresh tokens existed;
	// those legacy tokens keep their original long expiry until they age out.
	err := s.db.QueryRow(
		`SELECT u.id, u.username, u.role, u.created_at, u.banned, u.email, u.phone,
		        CASE WHEN t.access_expires_at > 0 THEN t.access_expires_at
		             ELSE t.expires_at END
		 FROM user_tokens t JOIN users u ON u.id = t.user_id
		 WHERE t.token_hash = ?`,
		tokenHash(token),
	).Scan(&user.ID, &user.Username, &user.Role, &created, &banned, &user.Email, &user.Phone, &expires)
	if errors.Is(err, sql.ErrNoRows) {
		return User{}, ErrInvalidToken
	}
	if err != nil {
		return User{}, fmt.Errorf("account store %s: authenticate: %w", s.path, err)
	}
	// Bans revoke tokens, so this only guards a token that slipped in during
	// the ban transaction; it must never authenticate a banned account.
	if banned {
		return User{}, ErrInvalidToken
	}
	if s.now().UTC().UnixMilli() >= expires {
		// An expired access token must not take the session row with it:
		// RefreshSession rotates that row, so only drop it once the session
		// itself has ended.
		_, _ = s.db.Exec(
			`DELETE FROM user_tokens WHERE token_hash = ? AND expires_at <= ?`,
			tokenHash(token), unixMillis(s.now().UTC()),
		)
		return User{}, ErrInvalidToken
	}
	now := s.now().UTC()
	// Authenticated traffic is the only evidence that a login is active. Touch
	// at most once a minute so normal API reads do not turn into hot writes.
	// This is bookkeeping for the online indicator: a failed touch must not
	// reject an otherwise valid token, because every caller maps an
	// Authenticate error to 401 and the client then discards its session.
	_, _ = s.db.Exec(
		`UPDATE user_tokens SET last_seen_at = ?
		 WHERE token_hash = ? AND last_seen_at < ?`,
		unixMillis(now), tokenHash(token), unixMillis(now.Add(-sessionTouchInterval)),
	)
	user.CreatedAt = timeFromMillis(created)
	return user, nil
}

// RefreshSession rotates a refresh token and returns a fresh access/refresh
// pair for the same session. Presenting a token that was already rotated
// revokes the whole session, except for one bounded case: a retry within
// RefreshReuseGrace whose replacement token is still unused. That is the
// viewer that lost the rotation response, and retiring the undelivered
// replacement keeps the session alive. The retry is recorded on the retired
// row, so a session only ever tolerates one: a second replayed token means
// two clients hold copies of the chain, and both are cut off. Once the
// replacement has been used, the presented token can only be a copy, so the
// session is revoked.
func (s *Store) RefreshSession(refreshToken string) (User, string, time.Time, string, time.Time, error) {
	refreshToken = strings.TrimSpace(refreshToken)
	if refreshToken == "" {
		return User{}, "", time.Time{}, "", time.Time{}, ErrInvalidToken
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	now := s.now().UTC()
	tx, err := s.db.Begin()
	if err != nil {
		return User{}, "", time.Time{}, "", time.Time{},
			fmt.Errorf("account store %s: begin refresh: %w", s.path, err)
	}
	defer tx.Rollback()
	var (
		userID    string
		sessionID string
		expires   int64
		rotated   int64
		replayed  int64
	)
	err = tx.QueryRow(
		`SELECT user_id, session_id, expires_at, rotated_at, replayed_at
		 FROM refresh_tokens WHERE token_hash = ?`,
		tokenHash(refreshToken),
	).Scan(&userID, &sessionID, &expires, &rotated, &replayed)
	if errors.Is(err, sql.ErrNoRows) {
		return User{}, "", time.Time{}, "", time.Time{}, ErrInvalidToken
	}
	if err != nil {
		return User{}, "", time.Time{}, "", time.Time{},
			fmt.Errorf("account store %s: refresh lookup: %w", s.path, err)
	}
	retire := tokenHash(refreshToken)
	if rotated != 0 {
		grace := s.refreshGrace.Milliseconds()
		if replayed != 0 || unixMillis(now)-rotated > grace {
			if err := revokeSessionLocked(tx, userID, sessionID); err != nil {
				return User{}, "", time.Time{}, "", time.Time{}, err
			}
			if err := tx.Commit(); err != nil {
				return User{}, "", time.Time{}, "", time.Time{},
					fmt.Errorf("account store %s: commit refresh replay: %w", s.path, err)
			}
			return User{}, "", time.Time{}, "", time.Time{}, ErrRefreshReused
		}
		var (
			replacement        string
			replacementCreated int64
		)
		err = tx.QueryRow(
			`SELECT token_hash, created_at FROM refresh_tokens
			 WHERE user_id = ? AND session_id = ? AND rotated_at = 0 AND replayed_at = 0`,
			userID, sessionID,
		).Scan(&replacement, &replacementCreated)
		if errors.Is(err, sql.ErrNoRows) {
			return User{}, "", time.Time{}, "", time.Time{}, ErrInvalidToken
		}
		if err != nil {
			return User{}, "", time.Time{}, "", time.Time{},
				fmt.Errorf("account store %s: refresh replacement lookup: %w", s.path, err)
		}
		var replays int
		if err := tx.QueryRow(
			`SELECT COUNT(*) FROM refresh_tokens
			 WHERE user_id = ? AND session_id = ? AND replayed_at <> 0`,
			userID, sessionID,
		).Scan(&replays); err != nil {
			return User{}, "", time.Time{}, "", time.Time{},
				fmt.Errorf("account store %s: count refresh replays: %w", s.path, err)
		}
		if replacementCreated != rotated || replays > 0 {
			if err := revokeSessionLocked(tx, userID, sessionID); err != nil {
				return User{}, "", time.Time{}, "", time.Time{}, err
			}
			if err := tx.Commit(); err != nil {
				return User{}, "", time.Time{}, "", time.Time{},
					fmt.Errorf("account store %s: commit refresh replay: %w", s.path, err)
			}
			return User{}, "", time.Time{}, "", time.Time{}, ErrRefreshReused
		}
		if _, err := tx.Exec(
			`UPDATE refresh_tokens SET replayed_at = ? WHERE token_hash = ?`,
			unixMillis(now), tokenHash(refreshToken),
		); err != nil {
			return User{}, "", time.Time{}, "", time.Time{},
				fmt.Errorf("account store %s: record refresh replay: %w", s.path, err)
		}
		retire = replacement
	}
	if expires <= unixMillis(now) {
		return User{}, "", time.Time{}, "", time.Time{}, ErrInvalidToken
	}
	var (
		user    User
		created int64
		banned  bool
	)
	err = tx.QueryRow(`SELECT username, role, created_at, banned FROM users WHERE id = ?`, userID).
		Scan(&user.Username, &user.Role, &created, &banned)
	if errors.Is(err, sql.ErrNoRows) {
		return User{}, "", time.Time{}, "", time.Time{}, ErrInvalidToken
	}
	if err != nil {
		return User{}, "", time.Time{}, "", time.Time{},
			fmt.Errorf("account store %s: refresh user lookup: %w", s.path, err)
	}
	if banned {
		if err := revokeSessionLocked(tx, userID, sessionID); err != nil {
			return User{}, "", time.Time{}, "", time.Time{}, err
		}
		if err := tx.Commit(); err != nil {
			return User{}, "", time.Time{}, "", time.Time{},
				fmt.Errorf("account store %s: commit banned refresh: %w", s.path, err)
		}
		return User{}, "", time.Time{}, "", time.Time{}, ErrAccountBanned
	}
	token, err := newToken()
	if err != nil {
		return User{}, "", time.Time{}, "", time.Time{}, err
	}
	refresh, err := newToken()
	if err != nil {
		return User{}, "", time.Time{}, "", time.Time{}, err
	}
	accessExpires := now.Add(s.accessTTL)
	sessionExpires := now.Add(s.tokenTTL)
	res, err := tx.Exec(
		`UPDATE user_tokens
		 SET token_hash = ?, created_at = ?, expires_at = ?, access_expires_at = ?,
		     last_seen_at = ?
		 WHERE user_id = ? AND session_id = ?`,
		tokenHash(token), unixMillis(now), unixMillis(sessionExpires),
		unixMillis(accessExpires), unixMillis(now), userID, sessionID,
	)
	if err != nil {
		return User{}, "", time.Time{}, "", time.Time{},
			fmt.Errorf("account store %s: rotate access token: %w", s.path, err)
	}
	if rows, err := res.RowsAffected(); err != nil {
		return User{}, "", time.Time{}, "", time.Time{}, err
	} else if rows == 0 {
		return User{}, "", time.Time{}, "", time.Time{}, ErrInvalidToken
	}
	if _, err := tx.Exec(
		`UPDATE refresh_tokens SET rotated_at = ?, replaced_by = ? WHERE token_hash = ?`,
		unixMillis(now), tokenHash(refresh), retire,
	); err != nil {
		return User{}, "", time.Time{}, "", time.Time{},
			fmt.Errorf("account store %s: retire refresh token: %w", s.path, err)
	}
	if _, err := tx.Exec(
		`INSERT INTO refresh_tokens
			(token_hash, user_id, session_id, created_at, expires_at)
		 VALUES (?, ?, ?, ?, ?)`,
		tokenHash(refresh), userID, sessionID, unixMillis(now), unixMillis(sessionExpires),
	); err != nil {
		return User{}, "", time.Time{}, "", time.Time{},
			fmt.Errorf("account store %s: save refresh token: %w", s.path, err)
	}
	if err := tx.Commit(); err != nil {
		return User{}, "", time.Time{}, "", time.Time{},
			fmt.Errorf("account store %s: commit refresh: %w", s.path, err)
	}
	user.ID = userID
	user.CreatedAt = timeFromMillis(created)
	return user, token, accessExpires, refresh, sessionExpires, nil
}

// revokeSessionLocked removes both the access and refresh rows of one login.
func revokeSessionLocked(tx *sql.Tx, userID, sessionID string) error {
	if _, err := tx.Exec(
		`DELETE FROM user_tokens WHERE user_id = ? AND session_id = ?`,
		userID, sessionID,
	); err != nil {
		return fmt.Errorf("account store: revoke session tokens: %w", err)
	}
	if _, err := tx.Exec(
		`DELETE FROM refresh_tokens WHERE user_id = ? AND session_id = ?`,
		userID, sessionID,
	); err != nil {
		return fmt.Errorf("account store: revoke session refresh tokens: %w", err)
	}
	return nil
}

// Logout drops the session that owns this access token, including its refresh
// token, so a copied refresh token cannot outlive an explicit sign-out.
func (s *Store) Logout(token string) error {
	token = strings.TrimSpace(token)
	if token == "" {
		return nil
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	var userID, sessionID string
	err := s.db.QueryRow(
		`SELECT user_id, session_id FROM user_tokens WHERE token_hash = ?`,
		tokenHash(token),
	).Scan(&userID, &sessionID)
	if errors.Is(err, sql.ErrNoRows) {
		return nil
	}
	if err != nil {
		return fmt.Errorf("account store %s: logout lookup: %w", s.path, err)
	}
	tx, err := s.db.Begin()
	if err != nil {
		return fmt.Errorf("account store %s: begin logout: %w", s.path, err)
	}
	defer tx.Rollback()
	if err := revokeSessionLocked(tx, userID, sessionID); err != nil {
		return err
	}
	if err := tx.Commit(); err != nil {
		return fmt.Errorf("account store %s: commit logout: %w", s.path, err)
	}
	return nil
}

// Sessions lists every live login. It retains the original all-sessions
// contract for existing clients; the console uses SessionsPage for stable,
// bounded pages and online activity.
func (s *Store) Sessions(userID, currentToken string) ([]Session, error) {
	sessions, _, err := s.SessionsPage(userID, currentToken, 0, 0)
	return sessions, err
}

// SessionsPage lists stable pages of live logins, newest login first. A zero
// limit returns every live login, preserving the older API behaviour. Expired
// rows are pruned before both COUNT and SELECT so total never includes a login
// that cannot authenticate. Online means an authenticated request in the last
// SessionOnlineWindow; it is deliberately separate from refresh-token validity.
func (s *Store) SessionsPage(userID, currentToken string, limit, offset int) ([]Session, int, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	now := s.now().UTC()
	if _, err := s.db.Exec(`DELETE FROM user_tokens WHERE expires_at <= ?`, unixMillis(now)); err != nil {
		return nil, 0, fmt.Errorf("account store %s: prune sessions: %w", s.path, err)
	}
	if _, err := s.db.Exec(`DELETE FROM refresh_tokens WHERE expires_at <= ?`, unixMillis(now)); err != nil {
		return nil, 0, fmt.Errorf("account store %s: prune refresh tokens: %w", s.path, err)
	}
	var total int
	if err := s.db.QueryRow(
		`SELECT COUNT(*) FROM user_tokens WHERE user_id = ?`, userID,
	).Scan(&total); err != nil {
		return nil, 0, fmt.Errorf("account store %s: count sessions: %w", s.path, err)
	}
	query := `SELECT session_id, device_id, device_name, login_at, expires_at,
	                last_seen_at, token_hash, login_ip, login_location
	          FROM user_tokens WHERE user_id = ?
	          ORDER BY login_at DESC, session_id`
	args := []any{userID}
	if limit > 0 {
		query += ` LIMIT ? OFFSET ?`
		args = append(args, limit, offset)
	}
	rows, err := s.db.Query(query, args...)
	if err != nil {
		return nil, 0, fmt.Errorf("account store %s: list sessions: %w", s.path, err)
	}
	defer rows.Close()
	current := ""
	if strings.TrimSpace(currentToken) != "" {
		current = tokenHash(strings.TrimSpace(currentToken))
	}
	out := make([]Session, 0)
	for rows.Next() {
		var (
			session    Session
			loginAt    int64
			expires    int64
			lastSeenAt int64
			hash       string
		)
		if err := rows.Scan(&session.ID, &session.DeviceID, &session.DeviceName,
			&loginAt, &expires, &lastSeenAt, &hash, &session.LoginIP,
			&session.Location); err != nil {
			return nil, 0, err
		}
		session.CreatedAt = timeFromMillis(loginAt)
		session.ExpiresAt = timeFromMillis(expires)
		session.LastSeenAt = timeFromMillis(lastSeenAt)
		session.Current = hash == current
		session.Online = session.Current || !session.LastSeenAt.IsZero() &&
			now.Before(session.LastSeenAt.Add(SessionOnlineWindow))
		out = append(out, session)
	}
	if err := rows.Err(); err != nil {
		return nil, 0, err
	}
	return out, total, nil
}

// SetSessionOrigin records where a login token was issued. It runs after the
// token row exists so refresh rotation keeps the original location instead of
// rewriting it from the refreshing device.
func (s *Store) SetSessionOrigin(token, clientIP, location string) error {
	hash := tokenHash(strings.TrimSpace(token))
	if hash == "" {
		return nil
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	if _, err := s.db.Exec(
		`UPDATE user_tokens SET login_ip = ?, login_location = ? WHERE token_hash = ?`,
		strings.TrimSpace(clientIP), strings.TrimSpace(location), hash,
	); err != nil {
		return fmt.Errorf("account store %s: record session origin: %w", s.path, err)
	}
	return nil
}

// RevokeOtherSessions deletes every login of the user except the caller's
// token and reports how many were removed. The caller must already be
// authenticated, so an empty token is rejected instead of removing everything.
func (s *Store) RevokeOtherSessions(userID, currentToken string) (int, error) {
	currentToken = strings.TrimSpace(currentToken)
	if currentToken == "" {
		return 0, ErrInvalidToken
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	tx, err := s.db.Begin()
	if err != nil {
		return 0, fmt.Errorf("account store %s: begin revoke other sessions: %w", s.path, err)
	}
	defer tx.Rollback()
	if _, err := tx.Exec(
		`DELETE FROM refresh_tokens WHERE user_id = ?
		 AND session_id IN (SELECT session_id FROM user_tokens WHERE user_id = ? AND token_hash <> ?)`,
		userID, userID, tokenHash(currentToken),
	); err != nil {
		return 0, fmt.Errorf("account store %s: revoke other refresh tokens: %w", s.path, err)
	}
	res, err := tx.Exec(
		`DELETE FROM user_tokens WHERE user_id = ? AND token_hash <> ?`,
		userID, tokenHash(currentToken),
	)
	if err != nil {
		return 0, fmt.Errorf("account store %s: revoke other sessions: %w", s.path, err)
	}
	affected, err := res.RowsAffected()
	if err != nil {
		return 0, fmt.Errorf("account store %s: revoke other sessions: %w", s.path, err)
	}
	if err := tx.Commit(); err != nil {
		return 0, fmt.Errorf("account store %s: commit revoke other sessions: %w", s.path, err)
	}
	return int(affected), nil
}

// RevokeAllSessions deletes every live login of the user and reports how many
// were removed. Administration uses it on another account; an account ending
// its own logins still goes through RevokeOtherSessions so the caller keeps
// the session it is using.
func (s *Store) RevokeAllSessions(userID string) (int, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	tx, err := s.db.Begin()
	if err != nil {
		return 0, fmt.Errorf("account store %s: begin revoke all sessions: %w", s.path, err)
	}
	defer tx.Rollback()
	if _, err := tx.Exec(`DELETE FROM refresh_tokens WHERE user_id = ?`, userID); err != nil {
		return 0, fmt.Errorf("account store %s: revoke all refresh tokens: %w", s.path, err)
	}
	res, err := tx.Exec(`DELETE FROM user_tokens WHERE user_id = ?`, userID)
	if err != nil {
		return 0, fmt.Errorf("account store %s: revoke all sessions: %w", s.path, err)
	}
	affected, err := res.RowsAffected()
	if err != nil {
		return 0, fmt.Errorf("account store %s: revoke all sessions: %w", s.path, err)
	}
	if err := tx.Commit(); err != nil {
		return 0, fmt.Errorf("account store %s: commit revoke all sessions: %w", s.path, err)
	}
	return int(affected), nil
}

// RenameSession updates the display name of one live login. false means the
// id does not belong to this user or the session already expired. An empty or
// control-only name is rejected instead of silently clearing the device label.
func (s *Store) RenameSession(userID, sessionID, deviceName string) (bool, error) {
	sessionID = strings.TrimSpace(sessionID)
	if sessionID == "" {
		return false, nil
	}
	deviceName = normalizeText(deviceName, maxDeviceName)
	if deviceName == "" {
		return false, ErrInvalidDeviceName
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	res, err := s.db.Exec(
		`UPDATE user_tokens SET device_name = ?
		 WHERE user_id = ? AND session_id = ? AND expires_at > ?`,
		deviceName, userID, sessionID, unixMillis(s.now().UTC()),
	)
	if err != nil {
		return false, fmt.Errorf("account store %s: rename session: %w", s.path, err)
	}
	affected, err := res.RowsAffected()
	if err != nil {
		return false, err
	}
	return affected > 0, nil
}

// RevokeSession deletes one login by its public id. false means the id does
// not belong to this user or the session already expired.
func (s *Store) RevokeSession(userID, sessionID string) (bool, error) {
	sessionID = strings.TrimSpace(sessionID)
	if sessionID == "" {
		return false, nil
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	tx, err := s.db.Begin()
	if err != nil {
		return false, fmt.Errorf("account store %s: begin revoke session: %w", s.path, err)
	}
	defer tx.Rollback()
	res, err := tx.Exec(
		`DELETE FROM user_tokens WHERE user_id = ? AND session_id = ?`,
		userID, sessionID,
	)
	if err != nil {
		return false, fmt.Errorf("account store %s: revoke session: %w", s.path, err)
	}
	affected, err := res.RowsAffected()
	if err != nil {
		return false, err
	}
	if _, err := tx.Exec(
		`DELETE FROM refresh_tokens WHERE user_id = ? AND session_id = ?`,
		userID, sessionID,
	); err != nil {
		return false, fmt.Errorf("account store %s: revoke session refresh token: %w", s.path, err)
	}
	if err := tx.Commit(); err != nil {
		return false, fmt.Errorf("account store %s: commit revoke session: %w", s.path, err)
	}
	return affected > 0, nil
}

// Peers lists live address-book entries only. Tombstones stay visible through
// Snapshot so incremental clients can apply deletions.
func (s *Store) Peers(userID string) ([]Peer, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.peersLocked(userID)
}

func (s *Store) peersLocked(userID string) ([]Peer, error) {
	rows, err := s.db.Query(
		`SELECT peer_id, name, tags, note, group_id, position, updated_at, revision FROM address_book
		 WHERE user_id = ? AND deleted = 0 ORDER BY position, peer_id`,
		userID,
	)
	if err != nil {
		return nil, fmt.Errorf("account store %s: list address book: %w", s.path, err)
	}
	defer rows.Close()
	var out []Peer
	for rows.Next() {
		var (
			peer      Peer
			tags      string
			updatedAt int64
		)
		if err := rows.Scan(&peer.ID, &peer.Name, &tags, &peer.Note, &peer.GroupID, &peer.Position, &updatedAt, &peer.Revision); err != nil {
			return nil, err
		}
		peer.Tags = decodeTags(tags)
		peer.UpdatedAt = timeFromMillis(updatedAt)
		out = append(out, peer)
	}
	return out, rows.Err()
}

func (s *Store) groupsLocked(userID string) ([]Group, error) {
	rows, err := s.db.Query(
		`SELECT group_id, name, parent_id, position, updated_at, revision FROM address_book_groups
		 WHERE user_id = ? AND deleted = 0 ORDER BY position, name, group_id`,
		userID,
	)
	if err != nil {
		return nil, fmt.Errorf("account store %s: list address book groups: %w", s.path, err)
	}
	defer rows.Close()
	var out []Group
	for rows.Next() {
		var (
			group     Group
			updatedAt int64
		)
		if err := rows.Scan(&group.ID, &group.Name, &group.ParentID, &group.Position, &updatedAt, &group.Revision); err != nil {
			return nil, err
		}
		group.UpdatedAt = timeFromMillis(updatedAt)
		out = append(out, group)
	}
	return out, rows.Err()
}

// Snapshot returns the live address book, the current per-user revision and
// every row written after since, tombstones included. A since value outside
// the stored range (negative, or from a recreated database) falls back to a
// full history so the caller cannot miss deletions.
func (s *Store) Snapshot(userID string, since int64) (Snapshot, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	var revision int64
	err := s.db.QueryRow(`SELECT book_revision FROM users WHERE id = ?`, userID).Scan(&revision)
	if errors.Is(err, sql.ErrNoRows) {
		return Snapshot{}, ErrUnknownUser
	}
	if err != nil {
		return Snapshot{}, fmt.Errorf("account store %s: read address book revision: %w", s.path, err)
	}
	if since < 0 || since > revision {
		since = 0
	}
	peers, err := s.peersLocked(userID)
	if err != nil {
		return Snapshot{}, err
	}
	groups, err := s.groupsLocked(userID)
	if err != nil {
		return Snapshot{}, err
	}
	rows, err := s.db.Query(
		`SELECT peer_id, name, tags, note, group_id, position, updated_at, revision, deleted FROM address_book
		 WHERE user_id = ? AND revision > ? ORDER BY revision, peer_id`,
		userID, since,
	)
	if err != nil {
		return Snapshot{}, fmt.Errorf("account store %s: list address book changes: %w", s.path, err)
	}
	defer rows.Close()
	changes := make([]Peer, 0)
	for rows.Next() {
		var (
			peer      Peer
			tags      string
			updatedAt int64
			deleted   bool
		)
		if err := rows.Scan(&peer.ID, &peer.Name, &tags, &peer.Note, &peer.GroupID, &peer.Position, &updatedAt, &peer.Revision, &deleted); err != nil {
			return Snapshot{}, err
		}
		peer.Tags = decodeTags(tags)
		peer.UpdatedAt = timeFromMillis(updatedAt)
		peer.Deleted = deleted
		changes = append(changes, peer)
	}
	if err := rows.Err(); err != nil {
		return Snapshot{}, err
	}
	rows.Close()
	groupRows, err := s.db.Query(
		`SELECT group_id, name, parent_id, position, updated_at, revision, deleted FROM address_book_groups
		 WHERE user_id = ? AND revision > ? ORDER BY revision, group_id`,
		userID, since,
	)
	if err != nil {
		return Snapshot{}, fmt.Errorf("account store %s: list address book group changes: %w", s.path, err)
	}
	defer groupRows.Close()
	groupChanges := make([]Group, 0)
	for groupRows.Next() {
		var (
			group     Group
			updatedAt int64
			deleted   bool
		)
		if err := groupRows.Scan(&group.ID, &group.Name, &group.ParentID, &group.Position, &updatedAt, &group.Revision, &deleted); err != nil {
			return Snapshot{}, err
		}
		group.UpdatedAt = timeFromMillis(updatedAt)
		group.Deleted = deleted
		groupChanges = append(groupChanges, group)
	}
	if err := groupRows.Err(); err != nil {
		return Snapshot{}, err
	}
	if peers == nil {
		peers = []Peer{}
	}
	if groups == nil {
		groups = []Group{}
	}
	return Snapshot{
		Revision:     revision,
		Peers:        peers,
		Changes:      changes,
		Groups:       groups,
		GroupChanges: groupChanges,
	}, nil
}

// currentRevision reads the per-user counter inside the caller's transaction.
func currentRevision(tx *sql.Tx, userID string) (int64, error) {
	var revision int64
	err := tx.QueryRow(`SELECT book_revision FROM users WHERE id = ?`, userID).Scan(&revision)
	if errors.Is(err, sql.ErrNoRows) {
		return 0, ErrUnknownUser
	}
	return revision, err
}

// nextRevision advances the per-user counter inside the caller's transaction.
func nextRevision(tx *sql.Tx, userID string) (int64, error) {
	res, err := tx.Exec(`UPDATE users SET book_revision = book_revision + 1 WHERE id = ?`, userID)
	if err != nil {
		return 0, err
	}
	affected, err := res.RowsAffected()
	if err != nil {
		return 0, err
	}
	if affected == 0 {
		return 0, ErrUnknownUser
	}
	var revision int64
	if err := tx.QueryRow(`SELECT book_revision FROM users WHERE id = ?`, userID).Scan(&revision); err != nil {
		return 0, err
	}
	return revision, nil
}

// PeerEdit is one partial address-book write. A nil field keeps the stored
// value; an empty name, tag list, note or group id clears that field.
type PeerEdit struct {
	Name     *string
	Tags     *[]string
	GroupID  *string
	Position *int64
	Note     *string
}

// UpdatePeer applies a partial address-book edit. Nil fields keep the previous
// value; an empty name or tag list clears that field. Editing a tombstoned
// peer revives it with a new revision.
func (s *Store) UpdatePeer(userID, peerID string, name *string, tags *[]string) (Peer, error) {
	return s.UpdatePeerWithGroup(userID, peerID, name, tags, nil)
}

// UpdatePeerWithGroup is UpdatePeer plus an optional group move, applied in the
// same revision. An empty group id removes the peer from its group.
func (s *Store) UpdatePeerWithGroup(userID, peerID string, name *string, tags *[]string, groupID *string) (Peer, error) {
	return s.UpdatePeerWithGroupAt(userID, peerID, name, tags, groupID, 0)
}

// UpdatePeerWithGroupAt is UpdatePeerWithGroup with optimistic concurrency
// control. A positive ifRevision must equal the live row's current revision
// inside the write transaction; otherwise ErrPeerConflict is returned and
// nothing changes. Zero keeps the previous last-writer-wins behavior.
func (s *Store) UpdatePeerWithGroupAt(userID, peerID string, name *string, tags *[]string, groupID *string, ifRevision int64) (Peer, error) {
	return s.UpdatePeerEditAt(userID, peerID, PeerEdit{Name: name, Tags: tags, GroupID: groupID}, ifRevision)
}

// UpdatePeerAt is UpdatePeerWithGroupAt with an optional manual position.
// A nil position keeps the stored one; a negative value is rejected.
func (s *Store) UpdatePeerAt(userID, peerID string, name *string, tags *[]string, groupID *string, position *int64, ifRevision int64) (Peer, error) {
	return s.UpdatePeerEditAt(userID, peerID,
		PeerEdit{Name: name, Tags: tags, GroupID: groupID, Position: position}, ifRevision)
}

// UpdatePeerEditAt applies a partial edit, including the free-text note, in one
// revision. The note is trimmed and capped like a name; it never affects any
// connection or permission decision.
func (s *Store) UpdatePeerEditAt(userID, peerID string, edit PeerEdit, ifRevision int64) (Peer, error) {
	if !registry.ValidID(peerID) {
		return Peer{}, ErrInvalidPeerID
	}
	if edit.GroupID != nil && *edit.GroupID != "" && !registry.ValidID(*edit.GroupID) {
		return Peer{}, ErrInvalidGroupID
	}
	if edit.Position != nil && *edit.Position < 0 {
		return Peer{}, ErrInvalidPosition
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.updatePeerLocked(userID, peerID, edit, ifRevision)
}

func (s *Store) updatePeerLocked(userID, peerID string, edit PeerEdit, ifRevision int64) (Peer, error) {
	var cleanName, cleanNote string
	var cleanTags []string
	if edit.Name != nil {
		cleanName = normalizeText(*edit.Name, maxName)
	}
	if edit.Note != nil {
		cleanNote = normalizeText(*edit.Note, maxNote)
	}
	if edit.Tags != nil {
		cleanTags = normalizeTags(*edit.Tags)
	}
	tx, err := s.db.Begin()
	if err != nil {
		return Peer{}, fmt.Errorf("account store %s: begin address book update: %w", s.path, err)
	}
	defer tx.Rollback()
	if edit.GroupID != nil && *edit.GroupID != "" {
		live, err := liveGroupLocked(tx, userID, *edit.GroupID)
		if err != nil {
			return Peer{}, err
		}
		if !live {
			return Peer{}, ErrUnknownGroup
		}
	}
	updatedName := ""
	updatedNote := ""
	var existingTags string
	updatedGroup := ""
	var (
		updatedPosition int64
		currentRevision int64
		deleted         bool
	)
	err = tx.QueryRow(
		`SELECT name, tags, note, group_id, position, revision, deleted FROM address_book WHERE user_id = ? AND peer_id = ?`,
		userID, peerID,
	).Scan(&updatedName, &existingTags, &updatedNote, &updatedGroup, &updatedPosition, &currentRevision, &deleted)
	found := err == nil
	if err != nil && !errors.Is(err, sql.ErrNoRows) {
		return Peer{}, fmt.Errorf("account store %s: read address book entry: %w", s.path, err)
	}
	if ifRevision > 0 && (!found || deleted || currentRevision != ifRevision) {
		return Peer{}, ErrPeerConflict
	}
	updatedTags := decodeTags(existingTags)
	if edit.Name != nil {
		updatedName = cleanName
	}
	if edit.Note != nil {
		updatedNote = cleanNote
	}
	if edit.Tags != nil {
		updatedTags = cleanTags
	}
	if edit.GroupID != nil {
		updatedGroup = *edit.GroupID
	}
	if edit.Position != nil {
		updatedPosition = *edit.Position
	}
	revision, err := nextRevision(tx, userID)
	if err != nil {
		return Peer{}, fmt.Errorf("account store %s: advance address book revision: %w", s.path, err)
	}
	now := s.now().UTC()
	if _, err := tx.Exec(
		`INSERT INTO address_book (user_id, peer_id, name, tags, note, group_id, position, updated_at, revision, deleted)
		 VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, false)
		 ON CONFLICT(user_id, peer_id) DO UPDATE SET
			name = excluded.name, tags = excluded.tags, note = excluded.note,
			group_id = excluded.group_id, position = excluded.position,
			updated_at = excluded.updated_at, revision = excluded.revision, deleted = false`,
		userID, peerID, updatedName, encodeTags(updatedTags), updatedNote, updatedGroup, updatedPosition,
		unixMillis(now), revision,
	); err != nil {
		return Peer{}, fmt.Errorf("account store %s: update address book entry: %w", s.path, err)
	}
	if err := tx.Commit(); err != nil {
		return Peer{}, fmt.Errorf("account store %s: commit address book entry: %w", s.path, err)
	}
	return Peer{
		ID:        peerID,
		Name:      updatedName,
		Tags:      updatedTags,
		Note:      updatedNote,
		GroupID:   updatedGroup,
		UpdatedAt: now,
		Position:  updatedPosition,
		Revision:  revision,
	}, nil
}

// SetPeerGroup moves a live peer between groups without touching its name or
// tags. Assigning the current group is a no-op and does not advance revisions.
func (s *Store) SetPeerGroup(userID, peerID, groupID string) (Peer, error) {
	return s.SetPeerGroupAt(userID, peerID, groupID, 0)
}

// SetPeerGroupAt is SetPeerGroup with the same optimistic concurrency contract
// as UpdatePeerWithGroupAt. Zero ifRevision keeps last-writer-wins.
func (s *Store) SetPeerGroupAt(userID, peerID, groupID string, ifRevision int64) (Peer, error) {
	if !registry.ValidID(peerID) {
		return Peer{}, ErrInvalidPeerID
	}
	if groupID != "" && !registry.ValidID(groupID) {
		return Peer{}, ErrInvalidGroupID
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	tx, err := s.db.Begin()
	if err != nil {
		return Peer{}, fmt.Errorf("account store %s: begin address book group move: %w", s.path, err)
	}
	defer tx.Rollback()
	if groupID != "" {
		live, err := liveGroupLocked(tx, userID, groupID)
		if err != nil {
			return Peer{}, err
		}
		if !live {
			return Peer{}, ErrUnknownGroup
		}
	}
	var (
		peer      Peer
		tags      string
		updatedAt int64
	)
	err = tx.QueryRow(
		`SELECT peer_id, name, tags, note, group_id, position, updated_at, revision FROM address_book
		 WHERE user_id = ? AND peer_id = ? AND deleted = 0`,
		userID, peerID,
	).Scan(&peer.ID, &peer.Name, &tags, &peer.Note, &peer.GroupID, &peer.Position, &updatedAt, &peer.Revision)
	if errors.Is(err, sql.ErrNoRows) {
		return Peer{}, ErrUnknownPeer
	}
	if err != nil {
		return Peer{}, fmt.Errorf("account store %s: read address book entry: %w", s.path, err)
	}
	if ifRevision > 0 && peer.Revision != ifRevision {
		return Peer{}, ErrPeerConflict
	}
	peer.Tags = decodeTags(tags)
	peer.UpdatedAt = timeFromMillis(updatedAt)
	if peer.GroupID == groupID {
		return peer, nil
	}
	revision, err := nextRevision(tx, userID)
	if err != nil {
		return Peer{}, fmt.Errorf("account store %s: advance address book revision: %w", s.path, err)
	}
	now := s.now().UTC()
	if _, err := tx.Exec(
		`UPDATE address_book SET group_id = ?, updated_at = ?, revision = ?
		 WHERE user_id = ? AND peer_id = ?`,
		groupID, unixMillis(now), revision, userID, peerID,
	); err != nil {
		return Peer{}, fmt.Errorf("account store %s: move address book entry: %w", s.path, err)
	}
	if err := tx.Commit(); err != nil {
		return Peer{}, fmt.Errorf("account store %s: commit address book group move: %w", s.path, err)
	}
	peer.GroupID = groupID
	peer.UpdatedAt = now
	peer.Revision = revision
	return peer, nil
}

// PeerGroupMove identifies one live address-book peer and, when positive, the
// per-peer revision the caller read before requesting the move.
type PeerGroupMove struct {
	ID         string
	IfRevision int64
}

// PeerGroupMoveBatch is the result of one atomic group move. Revision is the
// shared new peer revision when at least one row moved, or the unchanged book
// revision when every requested peer already belonged to the target group.
type PeerGroupMoveBatch struct {
	Revision  int64
	Moved     []Peer
	Unchanged []string
}

// MovePeersToGroup atomically moves up to MaxAddressBookMoveBatch live peers
// into groupID. An empty groupID moves them to Ungrouped. Every peer must
// exist and every supplied if-revision must match before any row is changed;
// unknown peers, stale revisions or an unknown group therefore roll back the
// whole call. All rows actually moved share one new revision, and a batch that
// only repeats the current group does not advance the book revision.
func (s *Store) MovePeersToGroup(userID, groupID string, moves []PeerGroupMove) (PeerGroupMoveBatch, error) {
	if len(moves) == 0 || len(moves) > MaxAddressBookMoveBatch {
		return PeerGroupMoveBatch{}, ErrInvalidPeerBatch
	}
	if groupID != "" && !registry.ValidID(groupID) {
		return PeerGroupMoveBatch{}, ErrInvalidGroupID
	}
	seen := make(map[string]bool, len(moves))
	for _, move := range moves {
		if !registry.ValidID(move.ID) || move.IfRevision < 0 || seen[move.ID] {
			return PeerGroupMoveBatch{}, ErrInvalidPeerBatch
		}
		seen[move.ID] = true
	}

	s.mu.Lock()
	defer s.mu.Unlock()
	tx, err := s.db.Begin()
	if err != nil {
		return PeerGroupMoveBatch{}, fmt.Errorf("account store %s: begin address book batch move: %w", s.path, err)
	}
	defer tx.Rollback()

	if groupID != "" {
		live, err := liveGroupLocked(tx, userID, groupID)
		if err != nil {
			return PeerGroupMoveBatch{}, err
		}
		if !live {
			return PeerGroupMoveBatch{}, ErrUnknownGroup
		}
	}
	var bookRevision int64
	err = tx.QueryRow(`SELECT book_revision FROM users WHERE id = ?`, userID).Scan(&bookRevision)
	if errors.Is(err, sql.ErrNoRows) {
		return PeerGroupMoveBatch{}, ErrUnknownUser
	}
	if err != nil {
		return PeerGroupMoveBatch{}, fmt.Errorf("account store %s: read address book revision: %w", s.path, err)
	}

	result := PeerGroupMoveBatch{
		Revision:  bookRevision,
		Moved:     make([]Peer, 0, len(moves)),
		Unchanged: make([]string, 0, len(moves)),
	}
	pending := make([]Peer, 0, len(moves))
	for _, move := range moves {
		var (
			peer      Peer
			tags      string
			updatedAt int64
		)
		err := tx.QueryRow(
			`SELECT peer_id, name, tags, note, group_id, position, updated_at, revision FROM address_book
			 WHERE user_id = ? AND peer_id = ? AND deleted = 0`,
			userID, move.ID,
		).Scan(&peer.ID, &peer.Name, &tags, &peer.Note, &peer.GroupID, &peer.Position, &updatedAt, &peer.Revision)
		if errors.Is(err, sql.ErrNoRows) {
			return PeerGroupMoveBatch{}, ErrUnknownPeer
		}
		if err != nil {
			return PeerGroupMoveBatch{}, fmt.Errorf("account store %s: read address book entry: %w", s.path, err)
		}
		if move.IfRevision > 0 && peer.Revision != move.IfRevision {
			return PeerGroupMoveBatch{}, ErrPeerConflict
		}
		peer.Tags = decodeTags(tags)
		peer.UpdatedAt = timeFromMillis(updatedAt)
		if peer.GroupID == groupID {
			result.Unchanged = append(result.Unchanged, peer.ID)
			continue
		}
		pending = append(pending, peer)
	}
	if len(pending) == 0 {
		return result, nil
	}

	revision, err := nextRevision(tx, userID)
	if err != nil {
		return PeerGroupMoveBatch{}, fmt.Errorf("account store %s: advance address book revision: %w", s.path, err)
	}
	now := s.now().UTC()
	for _, peer := range pending {
		res, err := tx.Exec(
			`UPDATE address_book SET group_id = ?, updated_at = ?, revision = ?
			 WHERE user_id = ? AND peer_id = ? AND deleted = 0`,
			groupID, unixMillis(now), revision, userID, peer.ID,
		)
		if err != nil {
			return PeerGroupMoveBatch{}, fmt.Errorf("account store %s: move address book entry: %w", s.path, err)
		}
		affected, err := res.RowsAffected()
		if err != nil {
			return PeerGroupMoveBatch{}, fmt.Errorf("account store %s: count address book move: %w", s.path, err)
		}
		if affected != 1 {
			return PeerGroupMoveBatch{}, ErrUnknownPeer
		}
		peer.GroupID = groupID
		peer.UpdatedAt = now
		peer.Revision = revision
		result.Moved = append(result.Moved, peer)
	}
	if err := tx.Commit(); err != nil {
		return PeerGroupMoveBatch{}, fmt.Errorf("account store %s: commit address book batch move: %w", s.path, err)
	}
	result.Revision = revision
	return result, nil
}

// UpsertGroup creates or renames one of the user's groups. Reusing a
// tombstoned id revives it with a new revision.
func (s *Store) UpsertGroup(userID, groupID, name string) (Group, error) {
	return s.UpsertGroupAt(userID, groupID, name, 0)
}

// UpsertGroupAt is UpsertGroup with an optional group revision token. A
// positive ifRevision must match the live group; a missing or tombstoned
// group, or one written since the client read it, reports ErrGroupConflict.
// Zero keeps last-writer-wins for older clients.
func (s *Store) UpsertGroupAt(userID, groupID, name string, ifRevision int64) (Group, error) {
	return s.UpdateGroupAt(userID, groupID, &name, nil, nil, ifRevision)
}

// UpdateGroupAt applies an optional rename and optional placement change to
// one group. A nil name or position keeps the stored value; a non-nil parentID
// moves the group, with an empty value promoting it to the root. New and
// revived groups require a name. Placement is validated inside the write
// transaction: the parent must be a live group of the same user, a moved group
// cannot land inside itself, and the resulting tree may not exceed
// maxGroupDepth.
func (s *Store) UpdateGroupAt(userID, groupID string, name *string, parentID *string, position *int64, ifRevision int64) (Group, error) {
	if !registry.ValidID(groupID) {
		return Group{}, ErrInvalidGroupID
	}
	var cleanName string
	if name != nil {
		cleanName = normalizeText(*name, maxName)
		if cleanName == "" {
			return Group{}, ErrInvalidGroupName
		}
	}
	var cleanParent string
	if parentID != nil {
		cleanParent = strings.TrimSpace(*parentID)
		if cleanParent != "" && !registry.ValidID(cleanParent) {
			return Group{}, ErrInvalidGroupID
		}
		if cleanParent == groupID {
			return Group{}, ErrGroupCycle
		}
	}
	if position != nil && *position < 0 {
		return Group{}, ErrInvalidPosition
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	tx, err := s.db.Begin()
	if err != nil {
		return Group{}, fmt.Errorf("account store %s: begin address book group write: %w", s.path, err)
	}
	defer tx.Rollback()
	var (
		storedName, storedParent        string
		storedPosition, currentRevision int64
		deleted                         bool
	)
	err = tx.QueryRow(
		`SELECT name, parent_id, position, revision, deleted FROM address_book_groups
		 WHERE user_id = ? AND group_id = ?`,
		userID, groupID,
	).Scan(&storedName, &storedParent, &storedPosition, &currentRevision, &deleted)
	exists := err == nil
	if err != nil && !errors.Is(err, sql.ErrNoRows) {
		return Group{}, fmt.Errorf("account store %s: read address book group: %w", s.path, err)
	}
	if ifRevision > 0 && (!exists || deleted || currentRevision != ifRevision) {
		return Group{}, ErrGroupConflict
	}
	creating := !exists || deleted
	if creating && name == nil {
		return Group{}, ErrInvalidGroupName
	}
	if creating {
		storedName = cleanName
		storedParent = ""
		storedPosition = 0
	} else if name != nil {
		storedName = cleanName
	}
	if position != nil {
		storedPosition = *position
	}
	validateDepth := creating || parentID != nil
	if parentID != nil {
		storedParent = cleanParent
	} else if creating {
		storedParent = ""
	} else if storedParent != "" {
		// A group revived after its parent was deleted would otherwise carry a
		// dangling link; deleting a parent promotes children, so treat any
		// parent that is no longer live as the root.
		live, err := liveGroupLocked(tx, userID, storedParent)
		if err != nil {
			return Group{}, err
		}
		if !live {
			storedParent = ""
		}
	}
	if validateDepth && storedParent != "" {
		parentDepth, err := groupParentDepthLocked(tx, userID, storedParent, groupID)
		if err != nil {
			return Group{}, err
		}
		height, err := groupHeightLocked(tx, userID, groupID, 0)
		if err != nil {
			return Group{}, err
		}
		if parentDepth+height > maxGroupDepth {
			return Group{}, ErrGroupDepth
		}
	}
	revision, err := nextRevision(tx, userID)
	if err != nil {
		return Group{}, fmt.Errorf("account store %s: advance address book revision: %w", s.path, err)
	}
	now := s.now().UTC()
	if _, err := tx.Exec(
		`INSERT INTO address_book_groups
			(user_id, group_id, name, parent_id, position, updated_at, revision, deleted)
		 VALUES (?, ?, ?, ?, ?, ?, ?, false)
		 ON CONFLICT(user_id, group_id) DO UPDATE SET
			name = excluded.name, parent_id = excluded.parent_id,
			position = excluded.position, updated_at = excluded.updated_at,
			revision = excluded.revision, deleted = false`,
		userID, groupID, storedName, storedParent, storedPosition, unixMillis(now), revision,
	); err != nil {
		return Group{}, fmt.Errorf("account store %s: write address book group: %w", s.path, err)
	}
	if err := tx.Commit(); err != nil {
		return Group{}, fmt.Errorf("account store %s: commit address book group: %w", s.path, err)
	}
	return Group{
		ID:        groupID,
		Name:      storedName,
		ParentID:  storedParent,
		Position:  storedPosition,
		UpdatedAt: now,
		Revision:  revision,
	}, nil
}

// groupParentDepthLocked reports how many live groups sit above parentID while
// rejecting an unknown or tombstoned parent and any parent chain that folds
// back onto the group being moved.
func groupParentDepthLocked(tx *sql.Tx, userID, parentID, groupID string) (int, error) {
	depth := 0
	current := parentID
	for current != "" {
		if current == groupID {
			return 0, ErrGroupCycle
		}
		depth++
		if depth > maxGroupDepth {
			return 0, ErrGroupDepth
		}
		var next string
		var deleted bool
		err := tx.QueryRow(
			`SELECT parent_id, deleted FROM address_book_groups
			 WHERE user_id = ? AND group_id = ?`,
			userID, current,
		).Scan(&next, &deleted)
		if errors.Is(err, sql.ErrNoRows) || (err == nil && deleted) {
			return 0, ErrUnknownGroup
		}
		if err != nil {
			return 0, fmt.Errorf("read address book group parent: %w", err)
		}
		current = next
	}
	return depth, nil
}

// groupHeightLocked counts the deepest live descendant chain below groupID.
// The depth argument bounds recursion on damaged data that still contains a
// cycle despite the write-time checks.
func groupHeightLocked(tx *sql.Tx, userID, groupID string, depth int) (int, error) {
	if depth > maxGroupDepth {
		return maxGroupDepth + 1, nil
	}
	rows, err := tx.Query(
		`SELECT group_id FROM address_book_groups
		 WHERE user_id = ? AND parent_id = ? AND deleted = 0`,
		userID, groupID,
	)
	if err != nil {
		return 0, fmt.Errorf("list address book children: %w", err)
	}
	var children []string
	for rows.Next() {
		var child string
		if err := rows.Scan(&child); err != nil {
			rows.Close()
			return 0, fmt.Errorf("list address book children: %w", err)
		}
		children = append(children, child)
	}
	if err := rows.Err(); err != nil {
		rows.Close()
		return 0, fmt.Errorf("list address book children: %w", err)
	}
	rows.Close()
	height := 1
	for _, child := range children {
		childHeight, err := groupHeightLocked(tx, userID, child, depth+1)
		if err != nil {
			return 0, err
		}
		if childHeight+1 > height {
			height = childHeight + 1
		}
		if height > maxGroupDepth {
			return height, nil
		}
	}
	return height, nil
}

// DeleteGroup tombstones a group and removes its live peers from it. Every
// moved peer gets its own revision so incremental clients see the new group.
// false means the group was already absent.
func (s *Store) DeleteGroup(userID, groupID string) (bool, error) {
	return s.DeleteGroupAt(userID, groupID, 0)
}

// DeleteGroupAt is DeleteGroup with an optional group revision token. A
// positive ifRevision that no longer matches the live group reports
// ErrGroupConflict before anything is written.
func (s *Store) DeleteGroupAt(userID, groupID string, ifRevision int64) (bool, error) {
	removed, _, err := s.DeleteGroupAtWithRevocations(userID, groupID, ifRevision)
	return removed, err
}

// DeleteGroupAtWithRevocations performs DeleteGroupAt and returns every group
// or everyone target grant scoped to the deleted address-book group. The rows
// are captured before the group name is cleared by the tombstone update.
func (s *Store) DeleteGroupAtWithRevocations(userID, groupID string, ifRevision int64) (bool, []RevokedTargetGrant, error) {
	if !registry.ValidID(groupID) {
		return false, nil, ErrInvalidGroupID
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	tx, err := s.db.Begin()
	if err != nil {
		return false, nil, fmt.Errorf("account store %s: begin address book group delete: %w", s.path, err)
	}
	defer tx.Rollback()
	var (
		deleted  bool
		live     int64
		parentID string
	)
	err = tx.QueryRow(
		`SELECT deleted, revision, parent_id FROM address_book_groups
		 WHERE user_id = ? AND group_id = ?`,
		userID, groupID,
	).Scan(&deleted, &live, &parentID)
	if errors.Is(err, sql.ErrNoRows) || (err == nil && deleted) {
		return false, nil, nil
	}
	if err != nil {
		return false, nil, fmt.Errorf("account store %s: read address book group: %w", s.path, err)
	}
	if ifRevision > 0 && live != ifRevision {
		return false, nil, ErrGroupConflict
	}
	revoked, err := s.revokedTargetGrantsLocked(tx,
		`t.owner_user_id = ? AND t.group_id = ?`, userID, groupID)
	if err != nil {
		return false, nil, err
	}
	revision, err := nextRevision(tx, userID)
	if err != nil {
		return false, nil, fmt.Errorf("account store %s: advance address book revision: %w", s.path, err)
	}
	now := s.now().UTC()
	if _, err := tx.Exec(
		`UPDATE address_book_groups SET name = '', updated_at = ?, revision = ?, deleted = 1
		 WHERE user_id = ? AND group_id = ?`,
		unixMillis(now), revision, userID, groupID,
	); err != nil {
		return false, nil, fmt.Errorf("account store %s: delete address book group: %w", s.path, err)
	}
	// Child groups move up to the deleted group's parent so the rest of the
	// tree keeps its shape. Each child gets its own revision so incremental
	// clients see the new parent link.
	childRows, err := tx.Query(
		`SELECT group_id FROM address_book_groups
		 WHERE user_id = ? AND parent_id = ? AND deleted = 0 ORDER BY group_id`,
		userID, groupID,
	)
	if err != nil {
		return false, nil, fmt.Errorf("account store %s: list child groups: %w", s.path, err)
	}
	var childIDs []string
	for childRows.Next() {
		var childID string
		if err := childRows.Scan(&childID); err != nil {
			childRows.Close()
			return false, nil, fmt.Errorf("account store %s: list child groups: %w", s.path, err)
		}
		childIDs = append(childIDs, childID)
	}
	if err := childRows.Err(); err != nil {
		childRows.Close()
		return false, nil, fmt.Errorf("account store %s: list child groups: %w", s.path, err)
	}
	childRows.Close()
	for _, childID := range childIDs {
		childRevision, err := nextRevision(tx, userID)
		if err != nil {
			return false, nil, fmt.Errorf("account store %s: advance address book revision: %w", s.path, err)
		}
		if _, err := tx.Exec(
			`UPDATE address_book_groups SET parent_id = ?, updated_at = ?, revision = ?
			 WHERE user_id = ? AND group_id = ?`,
			parentID, unixMillis(now), childRevision, userID, childID,
		); err != nil {
			return false, nil, fmt.Errorf("account store %s: promote child group: %w", s.path, err)
		}
	}
	rows, err := tx.Query(
		`SELECT peer_id FROM address_book
		 WHERE user_id = ? AND group_id = ? AND deleted = 0 ORDER BY peer_id`,
		userID, groupID,
	)
	if err != nil {
		return false, nil, fmt.Errorf("account store %s: list grouped peers: %w", s.path, err)
	}
	var peerIDs []string
	for rows.Next() {
		var peerID string
		if err := rows.Scan(&peerID); err != nil {
			rows.Close()
			return false, nil, fmt.Errorf("account store %s: list grouped peers: %w", s.path, err)
		}
		peerIDs = append(peerIDs, peerID)
	}
	if err := rows.Err(); err != nil {
		rows.Close()
		return false, nil, fmt.Errorf("account store %s: list grouped peers: %w", s.path, err)
	}
	rows.Close()
	for _, peerID := range peerIDs {
		peerRevision, err := nextRevision(tx, userID)
		if err != nil {
			return false, nil, fmt.Errorf("account store %s: advance address book revision: %w", s.path, err)
		}
		if _, err := tx.Exec(
			`UPDATE address_book SET group_id = '', updated_at = ?, revision = ?
			 WHERE user_id = ? AND peer_id = ?`,
			unixMillis(now), peerRevision, userID, peerID,
		); err != nil {
			return false, nil, fmt.Errorf("account store %s: ungroup address book entry: %w", s.path, err)
		}
	}
	// A scoped grant for a tombstoned group would otherwise linger and cover
	// nothing; revoke it with the group it was created for.
	if _, err := tx.Exec(
		`DELETE FROM address_book_grants WHERE owner_user_id = ? AND group_id = ?`,
		userID, groupID,
	); err != nil {
		return false, nil, fmt.Errorf("account store %s: revoke group grants: %w", s.path, err)
	}
	if _, err := tx.Exec(
		`DELETE FROM address_book_target_grants WHERE owner_user_id = ? AND group_id = ?`,
		userID, groupID,
	); err != nil {
		return false, nil, fmt.Errorf("account store %s: revoke group target grants: %w", s.path, err)
	}
	if err := tx.Commit(); err != nil {
		return false, nil, fmt.Errorf("account store %s: commit address book group delete: %w", s.path, err)
	}
	return true, revoked, nil
}

func liveGroupLocked(tx *sql.Tx, userID, groupID string) (bool, error) {
	var deleted bool
	err := tx.QueryRow(
		`SELECT deleted FROM address_book_groups WHERE user_id = ? AND group_id = ?`,
		userID, groupID,
	).Scan(&deleted)
	if errors.Is(err, sql.ErrNoRows) {
		return false, nil
	}
	if err != nil {
		return false, err
	}
	return !deleted, nil
}

// DeletePeer writes a tombstone instead of dropping the row. The name, tags,
// note and group are retained so the entry can be restored from the trash;
// PurgePeer removes it for good. false means there was no live entry,
// preserving the previous 404 behaviour.
func (s *Store) DeletePeer(userID, peerID string) (bool, error) {
	if !registry.ValidID(peerID) {
		return false, ErrInvalidPeerID
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.deletePeerLocked(userID, peerID, 0)
}

func (s *Store) deletePeerLocked(userID, peerID string, ifRevision int64) (bool, error) {
	tx, err := s.db.Begin()
	if err != nil {
		return false, fmt.Errorf("account store %s: begin address book delete: %w", s.path, err)
	}
	defer tx.Rollback()
	var (
		deleted         bool
		currentRevision int64
	)
	err = tx.QueryRow(
		`SELECT revision, deleted FROM address_book WHERE user_id = ? AND peer_id = ?`,
		userID, peerID,
	).Scan(&currentRevision, &deleted)
	if errors.Is(err, sql.ErrNoRows) {
		if ifRevision > 0 {
			return false, ErrPeerConflict
		}
		return false, nil
	}
	if err != nil {
		return false, fmt.Errorf("account store %s: read address book entry: %w", s.path, err)
	}
	if deleted {
		if ifRevision > 0 {
			return false, ErrPeerConflict
		}
		return false, nil
	}
	if ifRevision > 0 && currentRevision != ifRevision {
		return false, ErrPeerConflict
	}
	revision, err := nextRevision(tx, userID)
	if err != nil {
		return false, fmt.Errorf("account store %s: advance address book revision: %w", s.path, err)
	}
	if _, err := tx.Exec(
		`UPDATE address_book SET updated_at = ?, revision = ?, deleted = 1
		 WHERE user_id = ? AND peer_id = ?`,
		unixMillis(s.now().UTC()), revision, userID, peerID,
	); err != nil {
		return false, fmt.Errorf("account store %s: delete address book entry: %w", s.path, err)
	}
	if err := tx.Commit(); err != nil {
		return false, fmt.Errorf("account store %s: commit address book delete: %w", s.path, err)
	}
	return true, nil
}

// Trash lists the user's tombstoned entries newest first. Deleting keeps the
// entry's name, tags, note and group, so the trash shows what can be restored.
// The list is separate from Snapshot: viewers only need tombstones to drop
// deleted peers, not their contents.
func (s *Store) Trash(userID string) ([]Peer, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	rows, err := s.db.Query(
		`SELECT peer_id, name, tags, note, group_id, position, updated_at, revision
		 FROM address_book WHERE user_id = ? AND deleted = 1
		 ORDER BY updated_at DESC, peer_id`,
		userID,
	)
	if err != nil {
		return nil, fmt.Errorf("account store %s: list address book trash: %w", s.path, err)
	}
	defer rows.Close()
	peers := make([]Peer, 0)
	for rows.Next() {
		var (
			peer      Peer
			tags      string
			updatedAt int64
		)
		if err := rows.Scan(&peer.ID, &peer.Name, &tags, &peer.Note, &peer.GroupID,
			&peer.Position, &updatedAt, &peer.Revision); err != nil {
			return nil, fmt.Errorf("account store %s: read address book trash: %w", s.path, err)
		}
		peer.Tags = decodeTags(tags)
		peer.UpdatedAt = timeFromMillis(updatedAt)
		peer.Deleted = true
		peers = append(peers, peer)
	}
	if err := rows.Err(); err != nil {
		return nil, fmt.Errorf("account store %s: read address book trash: %w", s.path, err)
	}
	return peers, nil
}

// RestorePeer revives one tombstoned entry with the fields it had when it was
// deleted. A group deleted in the meantime is dropped so the restored entry
// does not point at a dead group. Restoring an entry that is already live (or
// was purged) returns ErrUnknownPeer.
func (s *Store) RestorePeer(userID, peerID string) (Peer, error) {
	if !registry.ValidID(peerID) {
		return Peer{}, ErrInvalidPeerID
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	tx, err := s.db.Begin()
	if err != nil {
		return Peer{}, fmt.Errorf("account store %s: begin address book restore: %w", s.path, err)
	}
	defer tx.Rollback()
	var groupID string
	err = tx.QueryRow(
		`SELECT group_id FROM address_book WHERE user_id = ? AND peer_id = ? AND deleted = 1`,
		userID, peerID,
	).Scan(&groupID)
	if errors.Is(err, sql.ErrNoRows) {
		return Peer{}, ErrUnknownPeer
	}
	if err != nil {
		return Peer{}, fmt.Errorf("account store %s: read address book trash entry: %w", s.path, err)
	}
	if groupID != "" {
		live, err := liveGroupLocked(tx, userID, groupID)
		if err != nil {
			return Peer{}, err
		}
		if !live {
			groupID = ""
		}
	}
	revision, err := nextRevision(tx, userID)
	if err != nil {
		return Peer{}, fmt.Errorf("account store %s: advance address book revision: %w", s.path, err)
	}
	now := s.now().UTC()
	if _, err := tx.Exec(
		`UPDATE address_book SET deleted = 0, group_id = ?, updated_at = ?, revision = ?
		 WHERE user_id = ? AND peer_id = ?`,
		groupID, unixMillis(now), revision, userID, peerID,
	); err != nil {
		return Peer{}, fmt.Errorf("account store %s: restore address book entry: %w", s.path, err)
	}
	var (
		peer Peer
		tags string
	)
	if err := tx.QueryRow(
		`SELECT peer_id, name, tags, note, group_id, position FROM address_book
		 WHERE user_id = ? AND peer_id = ?`,
		userID, peerID,
	).Scan(&peer.ID, &peer.Name, &tags, &peer.Note, &peer.GroupID, &peer.Position); err != nil {
		return Peer{}, fmt.Errorf("account store %s: read restored address book entry: %w", s.path, err)
	}
	if err := tx.Commit(); err != nil {
		return Peer{}, fmt.Errorf("account store %s: commit address book restore: %w", s.path, err)
	}
	peer.Tags = decodeTags(tags)
	peer.UpdatedAt = now
	peer.Revision = revision
	return peer, nil
}

// PurgePeer permanently removes one tombstoned entry. A live or missing entry
// is left alone (false), so the trash API cannot destroy a live peer.
func (s *Store) PurgePeer(userID, peerID string) (bool, error) {
	if !registry.ValidID(peerID) {
		return false, ErrInvalidPeerID
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	res, err := s.db.Exec(
		`DELETE FROM address_book WHERE user_id = ? AND peer_id = ? AND deleted = 1`,
		userID, peerID,
	)
	if err != nil {
		return false, fmt.Errorf("account store %s: purge address book entry: %w", s.path, err)
	}
	affected, err := res.RowsAffected()
	if err != nil {
		return false, fmt.Errorf("account store %s: purge address book entry: %w", s.path, err)
	}
	return affected > 0, nil
}

// EmptyTrash permanently removes every tombstoned entry and reports how many
// rows were dropped. Live entries are never touched.
func (s *Store) EmptyTrash(userID string) (int64, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	res, err := s.db.Exec(
		`DELETE FROM address_book WHERE user_id = ? AND deleted = 1`, userID,
	)
	if err != nil {
		return 0, fmt.Errorf("account store %s: empty address book trash: %w", s.path, err)
	}
	affected, err := res.RowsAffected()
	if err != nil {
		return 0, fmt.Errorf("account store %s: empty address book trash: %w", s.path, err)
	}
	return affected, nil
}

// ShareBook lets granteeUsername access the owner's live address book at the
// requested permission. An empty permission means read. Sharing the same user
// again updates the permission and keeps the original creation time.
func (s *Store) ShareBook(ownerID, granteeUsername, permission string) (Grant, error) {
	return s.ShareBookScoped(ownerID, granteeUsername, permission, "")
}

// ShareBookScoped shares the whole book when groupID is empty, otherwise only
// that group. Grants accumulate, so a user can hold whole-book read plus write
// on a single group.
func (s *Store) ShareBookScoped(ownerID, granteeUsername, permission, groupID string) (Grant, error) {
	permission, err := normalizePermission(permission)
	if err != nil {
		return Grant{}, err
	}
	groupID = strings.TrimSpace(groupID)
	if groupID != "" && !registry.ValidID(groupID) {
		return Grant{}, ErrInvalidGroupID
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.shareBookLocked(ownerID, granteeUsername, permission, groupID)
}

func (s *Store) shareBookLocked(ownerID, granteeUsername, permission, groupID string) (Grant, error) {
	granteeUsername = strings.TrimSpace(granteeUsername)
	var (
		granteeID string
		grantee   string
	)
	err := s.db.QueryRow(
		`SELECT id, username FROM users WHERE username = ?`, granteeUsername,
	).Scan(&granteeID, &grantee)
	if errors.Is(err, sql.ErrNoRows) {
		return Grant{}, ErrUnknownUser
	}
	if err != nil {
		return Grant{}, fmt.Errorf("account store %s: look up shared user: %w", s.path, err)
	}
	if granteeID == ownerID {
		return Grant{}, ErrSelfShare
	}
	if groupID != "" {
		live, err := s.groupLiveLocked(ownerID, groupID)
		if err != nil {
			return Grant{}, err
		}
		if !live {
			return Grant{}, ErrUnknownGroup
		}
	}
	if _, err := s.db.Exec(
		`INSERT INTO address_book_grants (owner_user_id, grantee_user_id, group_id, permission, created_at)
		 VALUES (?, ?, ?, ?, ?)
		 ON CONFLICT(owner_user_id, grantee_user_id, group_id) DO UPDATE SET permission = excluded.permission`,
		ownerID, granteeID, groupID, permission, unixMillis(s.now().UTC()),
	); err != nil {
		return Grant{}, fmt.Errorf("account store %s: share address book: %w", s.path, err)
	}
	var created int64
	if err := s.db.QueryRow(
		`SELECT created_at FROM address_book_grants
		 WHERE owner_user_id = ? AND grantee_user_id = ? AND group_id = ?`,
		ownerID, granteeID, groupID,
	).Scan(&created); err != nil {
		return Grant{}, fmt.Errorf("account store %s: read shared grant: %w", s.path, err)
	}
	return Grant{
		Username:   grantee,
		Permission: permission,
		GroupID:    groupID,
		CreatedAt:  timeFromMillis(created),
	}, nil
}

// ShareBookTarget grants the owner's book to an operator-managed account
// group or to every account. A group target requires the owner to belong to
// that group, so a normal account cannot broadcast its book into a scope it
// cannot see. Everyone grants are still stored per owner and revocable here.
func (s *Store) ShareBookTarget(ownerID, targetKind, targetID, permission, groupID string) (Grant, error) {
	targetKind, targetID, err := normalizeShareTarget(targetKind, targetID)
	if err != nil {
		return Grant{}, err
	}
	permission, err = normalizePermission(permission)
	if err != nil {
		return Grant{}, err
	}
	groupID = strings.TrimSpace(groupID)
	if groupID != "" && !registry.ValidID(groupID) {
		return Grant{}, ErrInvalidGroupID
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	var targetName string
	if targetKind == ShareTargetGroup {
		err := s.db.QueryRow(
			`SELECT name FROM account_groups WHERE id = ?`, targetID,
		).Scan(&targetName)
		if errors.Is(err, sql.ErrNoRows) {
			return Grant{}, ErrUnknownAccountGroup
		}
		if err != nil {
			return Grant{}, fmt.Errorf("account store %s: look up share target group: %w", s.path, err)
		}
		var role string
		err = s.db.QueryRow(
			`SELECT role FROM account_group_members WHERE group_id = ? AND user_id = ?`,
			targetID, ownerID,
		).Scan(&role)
		if errors.Is(err, sql.ErrNoRows) {
			return Grant{}, ErrShareTargetMember
		}
		if err != nil {
			return Grant{}, fmt.Errorf("account store %s: read share target membership: %w", s.path, err)
		}
	}
	if groupID != "" {
		live, err := s.groupLiveLocked(ownerID, groupID)
		if err != nil {
			return Grant{}, err
		}
		if !live {
			return Grant{}, ErrUnknownGroup
		}
	}
	if _, err := s.db.Exec(
		`INSERT INTO address_book_target_grants
			(owner_user_id, target_kind, target_id, group_id, permission, created_at)
		 VALUES (?, ?, ?, ?, ?, ?)
		 ON CONFLICT(owner_user_id, target_kind, target_id, group_id)
		 DO UPDATE SET permission = excluded.permission`,
		ownerID, targetKind, targetID, groupID, permission, unixMillis(s.now().UTC()),
	); err != nil {
		return Grant{}, fmt.Errorf("account store %s: share address book with target: %w", s.path, err)
	}
	var created int64
	if err := s.db.QueryRow(
		`SELECT created_at FROM address_book_target_grants
		 WHERE owner_user_id = ? AND target_kind = ? AND target_id = ? AND group_id = ?`,
		ownerID, targetKind, targetID, groupID,
	).Scan(&created); err != nil {
		return Grant{}, fmt.Errorf("account store %s: read target grant: %w", s.path, err)
	}
	return Grant{
		TargetKind: targetKind,
		TargetID:   targetID,
		TargetName: targetName,
		Permission: permission,
		GroupID:    groupID,
		CreatedAt:  timeFromMillis(created),
	}, nil
}

// UnshareBookTarget revokes every scope granted to one target.
func (s *Store) UnshareBookTarget(ownerID, targetKind, targetID string) error {
	_, err := s.UnshareBookTargetWithRevocations(ownerID, targetKind, targetID)
	return err
}

// UnshareBookTargetWithRevocations revokes every scope granted to one target
// and returns the deleted rows for auditing.
func (s *Store) UnshareBookTargetWithRevocations(ownerID, targetKind, targetID string) ([]RevokedTargetGrant, error) {
	targetKind, targetID, err := normalizeShareTarget(targetKind, targetID)
	if err != nil {
		return nil, err
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.deleteTargetGrantLocked(ownerID, targetKind, targetID, nil)
}

// UnshareBookTargetScope revokes one target grant: the whole-book scope when
// groupID is empty, otherwise that address-book group.
func (s *Store) UnshareBookTargetScope(ownerID, targetKind, targetID, groupID string) error {
	_, err := s.UnshareBookTargetScopeWithRevocations(ownerID, targetKind, targetID, groupID)
	return err
}

// UnshareBookTargetScopeWithRevocations revokes one target grant and returns
// the deleted row for auditing.
func (s *Store) UnshareBookTargetScopeWithRevocations(ownerID, targetKind, targetID, groupID string) ([]RevokedTargetGrant, error) {
	targetKind, targetID, err := normalizeShareTarget(targetKind, targetID)
	if err != nil {
		return nil, err
	}
	groupID = strings.TrimSpace(groupID)
	if groupID != "" && !registry.ValidID(groupID) {
		return nil, ErrInvalidGroupID
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.deleteTargetGrantLocked(ownerID, targetKind, targetID, &groupID)
}

func (s *Store) deleteTargetGrantLocked(ownerID, targetKind, targetID string, groupID *string) ([]RevokedTargetGrant, error) {
	where := `t.owner_user_id = ? AND t.target_kind = ? AND t.target_id = ?`
	args := []any{ownerID, targetKind, targetID}
	if groupID != nil {
		where += ` AND t.group_id = ?`
		args = append(args, *groupID)
	}
	tx, err := s.db.Begin()
	if err != nil {
		return nil, fmt.Errorf("account store %s: begin target unshare: %w", s.path, err)
	}
	defer tx.Rollback()
	revoked, err := s.revokedTargetGrantsLocked(tx, where, args...)
	if err != nil {
		return nil, err
	}
	query := `DELETE FROM address_book_target_grants
		WHERE owner_user_id = ? AND target_kind = ? AND target_id = ?`
	if groupID != nil {
		query += ` AND group_id = ?`
	}
	res, err := tx.Exec(query, args...)
	if err != nil {
		return nil, fmt.Errorf("account store %s: unshare address book target: %w", s.path, err)
	}
	affected, err := res.RowsAffected()
	if err != nil {
		return nil, err
	}
	if affected == 0 {
		return nil, ErrUnknownShare
	}
	if err := tx.Commit(); err != nil {
		return nil, fmt.Errorf("account store %s: commit target unshare: %w", s.path, err)
	}
	return revoked, nil
}

func (s *Store) revokedTargetGrantsLocked(tx *sql.Tx, where string, args ...any) ([]RevokedTargetGrant, error) {
	rows, err := tx.Query(
		`SELECT owner.username, t.target_kind, t.target_id, COALESCE(account_group.name, ''),
		        t.permission, t.group_id, COALESCE(book_group.name, '')
		 FROM address_book_target_grants t
		 JOIN users owner ON owner.id = t.owner_user_id
		 LEFT JOIN account_groups account_group
		   ON t.target_kind = 'group' AND account_group.id = t.target_id
		 LEFT JOIN address_book_groups book_group
		   ON book_group.user_id = t.owner_user_id AND book_group.group_id = t.group_id
		 WHERE `+where+`
		 ORDER BY owner.username COLLATE NOCASE, t.target_kind, t.group_id`,
		args...,
	)
	if err != nil {
		return nil, fmt.Errorf("account store %s: list revoked target grants: %w", s.path, err)
	}
	defer rows.Close()
	revoked := make([]RevokedTargetGrant, 0)
	for rows.Next() {
		var grant RevokedTargetGrant
		if err := rows.Scan(
			&grant.OwnerUsername, &grant.TargetKind, &grant.TargetID, &grant.TargetName,
			&grant.Permission, &grant.GroupID, &grant.GroupName,
		); err != nil {
			return nil, fmt.Errorf("account store %s: scan revoked target grant: %w", s.path, err)
		}
		revoked = append(revoked, grant)
	}
	if err := rows.Err(); err != nil {
		return nil, fmt.Errorf("account store %s: list revoked target grants: %w", s.path, err)
	}
	return revoked, nil
}

func normalizeShareTarget(targetKind, targetID string) (string, string, error) {
	targetKind = strings.ToLower(strings.TrimSpace(targetKind))
	targetID = strings.TrimSpace(targetID)
	switch targetKind {
	case ShareTargetGroup:
		if !registry.ValidID(targetID) {
			return "", "", ErrInvalidAccountGroupID
		}
		return targetKind, targetID, nil
	case ShareTargetEveryone:
		return targetKind, "", nil
	default:
		return "", "", ErrInvalidShareTarget
	}
}

func (s *Store) groupLiveLocked(userID, groupID string) (bool, error) {
	var deleted bool
	err := s.db.QueryRow(
		`SELECT deleted FROM address_book_groups WHERE user_id = ? AND group_id = ?`,
		userID, groupID,
	).Scan(&deleted)
	if errors.Is(err, sql.ErrNoRows) {
		return false, nil
	}
	if err != nil {
		return false, fmt.Errorf("account store %s: read address book group: %w", s.path, err)
	}
	return !deleted, nil
}

// UnshareBook revokes every grant between the pair, matching the original
// whole-book semantics. Unsharing a user who was never granted the book
// reports ErrUnknownShare so the API can answer 404.
func (s *Store) UnshareBook(ownerID, granteeUsername string) error {
	granteeUsername = strings.TrimSpace(granteeUsername)
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.unshareBookLocked(ownerID, granteeUsername)
}

// UnshareBookScope revokes one grant row: the whole-book grant when groupID is
// empty, otherwise that group's grant. Other scopes stay in place.
func (s *Store) UnshareBookScope(ownerID, granteeUsername, groupID string) error {
	groupID = strings.TrimSpace(groupID)
	if groupID != "" && !registry.ValidID(groupID) {
		return ErrInvalidGroupID
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.unshareBookScopeLocked(ownerID, granteeUsername, groupID)
}

func (s *Store) unshareBookScopeLocked(ownerID, granteeUsername, groupID string) error {
	res, err := s.db.Exec(
		`DELETE FROM address_book_grants
		 WHERE owner_user_id = ?
		   AND grantee_user_id = (SELECT id FROM users WHERE username = ?)
		   AND group_id = ?`,
		ownerID, granteeUsername, groupID,
	)
	if err != nil {
		return fmt.Errorf("account store %s: unshare address book scope: %w", s.path, err)
	}
	affected, err := res.RowsAffected()
	if err != nil {
		return err
	}
	if affected == 0 {
		return ErrUnknownShare
	}
	return nil
}

func (s *Store) unshareBookLocked(ownerID, granteeUsername string) error {
	res, err := s.db.Exec(
		`DELETE FROM address_book_grants
		 WHERE owner_user_id = ?
		   AND grantee_user_id = (SELECT id FROM users WHERE username = ?)`,
		ownerID, granteeUsername,
	)
	if err != nil {
		return fmt.Errorf("account store %s: unshare address book: %w", s.path, err)
	}
	affected, err := res.RowsAffected()
	if err != nil {
		return err
	}
	if affected == 0 {
		return ErrUnknownShare
	}
	return nil
}

// Grants lists both directions: users with access to this book, and owners
// whose books this user can access. Target grants (account group, everyone)
// carry TargetKind so the owner can tell them apart and revoke them.
func (s *Store) Grants(userID string) (outgoing, incoming []Grant, err error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if outgoing, err = s.grantsLocked(
		`SELECT u.username, g.permission, g.group_id, g.created_at FROM address_book_grants g
		 JOIN users u ON u.id = g.grantee_user_id
		 WHERE g.owner_user_id = ? ORDER BY u.username COLLATE NOCASE, g.group_id`,
		userID,
	); err != nil {
		return nil, nil, err
	}
	ownerTargets, err := s.targetGrantsLocked(
		`SELECT '', t.target_kind, t.target_id, COALESCE(g.name, ''), t.permission, t.group_id, t.created_at
		 FROM address_book_target_grants t
		 LEFT JOIN account_groups g ON g.id = t.target_id
		 WHERE t.owner_user_id = ? ORDER BY t.target_kind, g.name, t.group_id`,
		userID,
	)
	if err != nil {
		return nil, nil, err
	}
	outgoing = append(outgoing, ownerTargets...)
	if incoming, err = s.grantsLocked(
		`SELECT u.username, g.permission, g.group_id, g.created_at FROM address_book_grants g
		 JOIN users u ON u.id = g.owner_user_id
		 WHERE g.grantee_user_id = ? ORDER BY u.username COLLATE NOCASE, g.group_id`,
		userID,
	); err != nil {
		return nil, nil, err
	}
	granteeTargets, err := s.targetGrantsLocked(
		`SELECT u.username, t.target_kind, t.target_id, COALESCE(g.name, ''), t.permission, t.group_id, t.created_at
		 FROM address_book_target_grants t
		 JOIN users u ON u.id = t.owner_user_id
		 LEFT JOIN account_groups g ON g.id = t.target_id
		 WHERE t.owner_user_id <> ?
		   AND (t.target_kind = 'everyone' OR (t.target_kind = 'group' AND t.target_id IN (
				SELECT group_id FROM account_group_members WHERE user_id = ?)))
		 ORDER BY u.username COLLATE NOCASE, t.group_id`,
		userID, userID,
	)
	if err != nil {
		return nil, nil, err
	}
	incoming = append(incoming, granteeTargets...)
	return outgoing, incoming, nil
}

func (s *Store) targetGrantsLocked(query string, args ...any) ([]Grant, error) {
	rows, err := s.db.Query(query, args...)
	if err != nil {
		return nil, fmt.Errorf("account store %s: list address book target grants: %w", s.path, err)
	}
	defer rows.Close()
	out := make([]Grant, 0)
	for rows.Next() {
		var (
			grant   Grant
			created int64
		)
		if err := rows.Scan(
			&grant.Username, &grant.TargetKind, &grant.TargetID, &grant.TargetName,
			&grant.Permission, &grant.GroupID, &created,
		); err != nil {
			return nil, err
		}
		grant.CreatedAt = timeFromMillis(created)
		out = append(out, grant)
	}
	return out, rows.Err()
}

func (s *Store) grantsLocked(query, userID string) ([]Grant, error) {
	rows, err := s.db.Query(query, userID)
	if err != nil {
		return nil, fmt.Errorf("account store %s: list address book grants: %w", s.path, err)
	}
	defer rows.Close()
	out := make([]Grant, 0)
	for rows.Next() {
		var (
			grant   Grant
			created int64
		)
		if err := rows.Scan(&grant.Username, &grant.Permission, &grant.GroupID, &created); err != nil {
			return nil, err
		}
		grant.CreatedAt = timeFromMillis(created)
		out = append(out, grant)
	}
	return out, rows.Err()
}

// SharedBooks returns every address book shared with userID. Each book lists
// only the peers and groups its grants expose; Scopes carries the individual
// whole-book and group-level permissions. Owners are resolved first so the
// single database connection is free before each peer query runs.
func (s *Store) SharedBooks(userID string) ([]SharedBook, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	type ownerBook struct {
		id       string
		username string
		revision int64
		scopes   []SharedScope
	}
	var (
		owners []*ownerBook
		index  = make(map[string]*ownerBook)
	)
	collect := func(rows *sql.Rows) error {
		defer rows.Close()
		for rows.Next() {
			var (
				id         string
				username   string
				groupID    string
				permission string
				revision   int64
			)
			if err := rows.Scan(&id, &username, &groupID, &permission, &revision); err != nil {
				return err
			}
			book, ok := index[id]
			if !ok {
				book = &ownerBook{id: id, username: username, revision: revision}
				index[id] = book
				owners = append(owners, book)
			}
			book.scopes = append(book.scopes, SharedScope{GroupID: groupID, Permission: permission})
		}
		return rows.Err()
	}
	direct, err := s.db.Query(
		`SELECT u.id, u.username, g.group_id, g.permission, u.book_revision
		 FROM address_book_grants g
		 JOIN users u ON u.id = g.owner_user_id
		 WHERE g.grantee_user_id = ? ORDER BY u.username COLLATE NOCASE, g.group_id`,
		userID,
	)
	if err != nil {
		return nil, fmt.Errorf("account store %s: list shared books: %w", s.path, err)
	}
	if err := collect(direct); err != nil {
		return nil, err
	}
	// Account-group and everyone grants resolve through membership, so a
	// recipient sees the book as soon as they join the group and loses it when
	// they leave. The owner is never a grantee of their own book.
	targets, err := s.db.Query(
		`SELECT u.id, u.username, t.group_id, t.permission, u.book_revision
		 FROM address_book_target_grants t
		 JOIN users u ON u.id = t.owner_user_id
		 WHERE t.owner_user_id <> ?
		   AND (t.target_kind = 'everyone' OR (t.target_kind = 'group' AND t.target_id IN (
				SELECT group_id FROM account_group_members WHERE user_id = ?)))
		 ORDER BY u.username COLLATE NOCASE, t.group_id`,
		userID, userID,
	)
	if err != nil {
		return nil, fmt.Errorf("account store %s: list targeted shared books: %w", s.path, err)
	}
	if err := collect(targets); err != nil {
		return nil, err
	}
	out := make([]SharedBook, 0, len(owners))
	for _, item := range owners {
		peers, err := s.peersLocked(item.id)
		if err != nil {
			return nil, err
		}
		if peers == nil {
			peers = []Peer{}
		}
		groups, err := s.groupsLocked(item.id)
		if err != nil {
			return nil, err
		}
		whole := ""
		permission := ""
		for _, scope := range item.scopes {
			if permissionRank(scope.Permission) > permissionRank(permission) {
				permission = scope.Permission
			}
			if scope.GroupID != "" {
				continue
			}
			// Direct and target grants for the same book merge: keep the
			// strongest whole-book permission rather than the last row read.
			if permissionRank(scope.Permission) > permissionRank(whole) {
				whole = scope.Permission
			}
		}
		parents := make(map[string]string, len(groups))
		for _, group := range groups {
			parents[group.ID] = group.ParentID
		}
		permitted := make(map[string]string)
		for _, scope := range item.scopes {
			if scope.GroupID == "" {
				continue
			}
			ids, err := s.groupSubtreeLocked(item.id, scope.GroupID)
			if err != nil {
				return nil, err
			}
			for _, id := range ids {
				if permissionRank(scope.Permission) > permissionRank(permitted[id]) {
					permitted[id] = scope.Permission
				}
			}
		}
		// Ancestors of a permitted group stay visible as containers so the
		// nested tree keeps its shape; their own peers remain hidden.
		containers := make(map[string]bool)
		for id := range permitted {
			for parent := parents[id]; parent != "" && !containers[parent]; parent = parents[parent] {
				containers[parent] = true
			}
		}
		visiblePeers := make([]Peer, 0, len(peers))
		for _, peer := range peers {
			if whole != "" || permitted[peer.GroupID] != "" {
				visiblePeers = append(visiblePeers, peer)
			}
		}
		visibleGroups := make([]Group, 0, len(groups))
		for _, group := range groups {
			if whole != "" || permitted[group.ID] != "" || containers[group.ID] {
				visibleGroups = append(visibleGroups, group)
			}
		}
		out = append(out, SharedBook{
			Owner:      item.username,
			Permission: permission,
			Revision:   item.revision,
			Peers:      visiblePeers,
			Groups:     visibleGroups,
			Scopes:     item.scopes,
		})
	}
	return out, nil
}

// sharedGrants collects every grant a grantee holds on one owner. Unknown
// owners and missing grants both report ErrUnknownShare so the API does not
// leak usernames.
type sharedGrants struct {
	ownerID string
	whole   string
	groups  map[string]string
}

func (s *Store) sharedGrantsLocked(granteeID, ownerUsername string) (sharedGrants, error) {
	var ownerID string
	err := s.db.QueryRow(
		`SELECT id FROM users WHERE username = ?`, strings.TrimSpace(ownerUsername),
	).Scan(&ownerID)
	if errors.Is(err, sql.ErrNoRows) {
		return sharedGrants{}, ErrUnknownShare
	}
	if err != nil {
		return sharedGrants{}, fmt.Errorf("account store %s: look up shared owner: %w", s.path, err)
	}
	rows, err := s.db.Query(
		`SELECT group_id, permission FROM address_book_grants
		 WHERE owner_user_id = ? AND grantee_user_id = ?`,
		ownerID, granteeID,
	)
	if err != nil {
		return sharedGrants{}, fmt.Errorf("account store %s: read shared grants: %w", s.path, err)
	}
	out := sharedGrants{ownerID: ownerID, groups: make(map[string]string)}
	found := false
	var scoped []SharedScope
	for rows.Next() {
		var (
			groupID    string
			permission string
		)
		if err := rows.Scan(&groupID, &permission); err != nil {
			rows.Close()
			return sharedGrants{}, err
		}
		found = true
		if groupID == "" {
			out.whole = permission
		} else {
			scoped = append(scoped, SharedScope{GroupID: groupID, Permission: permission})
		}
	}
	if err := rows.Err(); err != nil {
		rows.Close()
		return sharedGrants{}, err
	}
	rows.Close()
	// Target grants resolve live: membership in the target account group (or
	// the everyone target) is checked at read time, and the owner never
	// receives their own book through a target grant.
	if ownerID != granteeID {
		targets, err := s.db.Query(
			`SELECT group_id, permission FROM address_book_target_grants
			 WHERE owner_user_id = ? AND (
				target_kind = 'everyone' OR (target_kind = 'group' AND target_id IN (
					SELECT group_id FROM account_group_members WHERE user_id = ?)))`,
			ownerID, granteeID,
		)
		if err != nil {
			return sharedGrants{}, fmt.Errorf("account store %s: read shared target grants: %w", s.path, err)
		}
		for targets.Next() {
			var (
				groupID    string
				permission string
			)
			if err := targets.Scan(&groupID, &permission); err != nil {
				targets.Close()
				return sharedGrants{}, err
			}
			found = true
			if groupID == "" {
				if permissionRank(permission) > permissionRank(out.whole) {
					out.whole = permission
				}
				continue
			}
			scoped = append(scoped, SharedScope{GroupID: groupID, Permission: permission})
		}
		if err := targets.Err(); err != nil {
			targets.Close()
			return sharedGrants{}, err
		}
		targets.Close()
	}
	if !found {
		return sharedGrants{}, ErrUnknownShare
	}
	// A group grant covers the named group and every group nested below it.
	// Expanding here keeps the permission check itself a map lookup.
	for _, scope := range scoped {
		ids, err := s.groupSubtreeLocked(ownerID, scope.GroupID)
		if err != nil {
			return sharedGrants{}, err
		}
		for _, id := range ids {
			if permissionRank(scope.Permission) > permissionRank(out.groups[id]) {
				out.groups[id] = scope.Permission
			}
		}
	}
	return out, nil
}

// groupSubtreeLocked lists rootID and every live group nested below it. The
// depth bound stops a damaged parent chain from looping forever.
func (s *Store) groupSubtreeLocked(ownerID, rootID string) ([]string, error) {
	rows, err := s.db.Query(
		`WITH RECURSIVE subtree(id, depth) AS (
			SELECT ?, 1
			UNION
			SELECT g.group_id, s.depth + 1 FROM address_book_groups g
			JOIN subtree s ON g.parent_id = s.id
			WHERE g.user_id = ? AND g.deleted = 0 AND s.depth < ?
		) SELECT id FROM subtree`,
		rootID, ownerID, maxGroupDepth,
	)
	if err != nil {
		return nil, fmt.Errorf("account store %s: read group subtree: %w", s.path, err)
	}
	defer rows.Close()
	var out []string
	for rows.Next() {
		var id string
		if err := rows.Scan(&id); err != nil {
			return nil, err
		}
		out = append(out, id)
	}
	return out, rows.Err()
}

// effective is the strongest permission covering groupID. The whole-book
// grant covers every group; a group grant covers its subtree.
func (g sharedGrants) effective(groupID string) string {
	best := g.whole
	if permission := g.groups[groupID]; permissionRank(permission) > permissionRank(best) {
		best = permission
	}
	return best
}

func (g sharedGrants) require(required, groupID string) error {
	if !permissionAllows(g.effective(groupID), required) {
		return ErrPermissionDenied
	}
	return nil
}

// peerGroupLocked reports the group a peer currently belongs to, including
// tombstones, so a scoped grantee can revive an entry without escaping its
// group. Unknown peers map to the ungrouped scope.
func (s *Store) peerGroupLocked(userID, peerID string) (string, error) {
	var groupID string
	err := s.db.QueryRow(
		`SELECT group_id FROM address_book WHERE user_id = ? AND peer_id = ?`,
		userID, peerID,
	).Scan(&groupID)
	if errors.Is(err, sql.ErrNoRows) {
		return "", nil
	}
	if err != nil {
		return "", fmt.Errorf("account store %s: read shared peer group: %w", s.path, err)
	}
	return groupID, nil
}

func permissionAllows(granted, required string) bool {
	return permissionRank(granted) >= permissionRank(required)
}

func permissionRank(permission string) int {
	switch permission {
	case PermissionControl:
		return 3
	case PermissionWrite:
		return 2
	case PermissionRead:
		return 1
	}
	return 0
}

func normalizePermission(permission string) (string, error) {
	switch normalized := strings.ToLower(strings.TrimSpace(permission)); normalized {
	case "", PermissionRead:
		return PermissionRead, nil
	case PermissionWrite, PermissionControl:
		return normalized, nil
	}
	return "", ErrInvalidPermission
}

// UpdateSharedPeer writes into another user's book through a write or control
// grant. The owner's revision advances so their own incremental clients see
// the change like any other edit.
func (s *Store) UpdateSharedPeer(granteeID, ownerUsername, peerID string, name *string, tags *[]string) (Peer, error) {
	return s.UpdateSharedPeerAt(granteeID, ownerUsername, peerID, name, tags, 0)
}

// UpdateSharedPeerAt is UpdateSharedPeer with an optional revision token.
// A positive ifRevision must match the owner's live row; zero keeps
// last-writer-wins for grantee writes. A group-scoped grant may only touch
// peers that currently live in that group.
func (s *Store) UpdateSharedPeerAt(granteeID, ownerUsername, peerID string, name *string, tags *[]string, ifRevision int64) (Peer, error) {
	if !registry.ValidID(peerID) {
		return Peer{}, ErrInvalidPeerID
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	grants, err := s.sharedGrantsLocked(granteeID, ownerUsername)
	if err != nil {
		return Peer{}, err
	}
	groupID, err := s.peerGroupLocked(grants.ownerID, peerID)
	if err != nil {
		return Peer{}, err
	}
	if err := grants.require(PermissionWrite, groupID); err != nil {
		return Peer{}, err
	}
	return s.updatePeerLocked(grants.ownerID, peerID, PeerEdit{Name: name, Tags: tags}, ifRevision)
}

// UpdateSharedPeerEditAt applies a partial edit, including the note, through a
// write or control grant. Group and position stay owner-side controls.
func (s *Store) UpdateSharedPeerEditAt(granteeID, ownerUsername, peerID string, edit PeerEdit, ifRevision int64) (Peer, error) {
	if !registry.ValidID(peerID) {
		return Peer{}, ErrInvalidPeerID
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	grants, err := s.sharedGrantsLocked(granteeID, ownerUsername)
	if err != nil {
		return Peer{}, err
	}
	groupID, err := s.peerGroupLocked(grants.ownerID, peerID)
	if err != nil {
		return Peer{}, err
	}
	if err := grants.require(PermissionWrite, groupID); err != nil {
		return Peer{}, err
	}
	edit.GroupID = nil
	edit.Position = nil
	return s.updatePeerLocked(grants.ownerID, peerID, edit, ifRevision)
}

func (s *Store) DeleteSharedPeer(granteeID, ownerUsername, peerID string) (bool, error) {
	return s.DeleteSharedPeerAt(granteeID, ownerUsername, peerID, 0)
}

// DeleteSharedPeerAt is DeleteSharedPeer with an optional revision token.
// Deleting a row that changed, vanished or was already tombstoned under a
// positive token returns ErrPeerConflict instead of reporting success.
func (s *Store) DeleteSharedPeerAt(granteeID, ownerUsername, peerID string, ifRevision int64) (bool, error) {
	if !registry.ValidID(peerID) {
		return false, ErrInvalidPeerID
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	grants, err := s.sharedGrantsLocked(granteeID, ownerUsername)
	if err != nil {
		return false, err
	}
	groupID, err := s.peerGroupLocked(grants.ownerID, peerID)
	if err != nil {
		return false, err
	}
	if err := grants.require(PermissionWrite, groupID); err != nil {
		return false, err
	}
	return s.deletePeerLocked(grants.ownerID, peerID, ifRevision)
}

// AddSharedPeer inserts a new peer into another user's book through a write or
// control grant. An existing live or tombstoned entry with the same id is
// overwritten and revived, matching the owner's own PATCH upsert behaviour.
func (s *Store) AddSharedPeer(granteeID, ownerUsername, peerID, name string, tags []string) (Peer, error) {
	return s.AddSharedPeerScoped(granteeID, ownerUsername, peerID, "", name, tags, 0)
}

// AddSharedPeerScoped adds a peer to the owner's ungrouped list (empty
// groupID) or to one group. Group grants may only write into their own group.
// A positive ifRevision is the owner's book revision the grantee last read;
// a mismatch means someone else wrote to the book in the meantime, so a new
// entry gets the same 409 protection as an update (it has no peer revision of
// its own to compare).
func (s *Store) AddSharedPeerScoped(granteeID, ownerUsername, peerID, groupID, name string, tags []string, ifRevision int64) (Peer, error) {
	return s.AddSharedPeerNoteScoped(granteeID, ownerUsername, peerID, groupID, name, tags, "", ifRevision)
}

// AddSharedPeerNoteScoped is AddSharedPeerScoped with the optional note that
// a grantee wrote for the new entry.
func (s *Store) AddSharedPeerNoteScoped(granteeID, ownerUsername, peerID, groupID, name string, tags []string, note string, ifRevision int64) (Peer, error) {
	if !registry.ValidID(peerID) {
		return Peer{}, ErrInvalidPeerID
	}
	groupID = strings.TrimSpace(groupID)
	if groupID != "" && !registry.ValidID(groupID) {
		return Peer{}, ErrInvalidGroupID
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	grants, err := s.sharedGrantsLocked(granteeID, ownerUsername)
	if err != nil {
		return Peer{}, err
	}
	var groupArg *string
	if groupID != "" {
		live, err := s.groupLiveLocked(grants.ownerID, groupID)
		if err != nil {
			return Peer{}, err
		}
		if !live {
			return Peer{}, ErrUnknownGroup
		}
		groupArg = &groupID
	}
	if err := grants.require(PermissionWrite, groupID); err != nil {
		return Peer{}, err
	}
	if ifRevision > 0 {
		var current int64
		// s.mu serialises every writer in this process, so the checked
		// revision cannot change before updatePeerLocked commits.
		err := s.db.QueryRow(`SELECT book_revision FROM users WHERE id = ?`, grants.ownerID).Scan(&current)
		if err != nil {
			return Peer{}, fmt.Errorf("account store %s: read shared address book revision: %w", s.path, err)
		}
		if current != ifRevision {
			return Peer{}, ErrPeerConflict
		}
	}
	return s.updatePeerLocked(grants.ownerID, peerID,
		PeerEdit{Name: &name, Tags: &tags, Note: &note, GroupID: groupArg}, 0)
}

// ShareBookAs lets a grantee with whole-book control permission manage
// another user's grants without being the owner.
func (s *Store) ShareBookAs(actorID, ownerUsername, granteeUsername, permission string) (Grant, error) {
	return s.ShareBookScopedAs(actorID, ownerUsername, granteeUsername, permission, "")
}

// ShareBookScopedAs is ShareBookAs for one group scope. Management still
// requires whole-book control, so a group controller cannot widen its reach.
func (s *Store) ShareBookScopedAs(actorID, ownerUsername, granteeUsername, permission, groupID string) (Grant, error) {
	permission, err := normalizePermission(permission)
	if err != nil {
		return Grant{}, err
	}
	groupID = strings.TrimSpace(groupID)
	if groupID != "" && !registry.ValidID(groupID) {
		return Grant{}, ErrInvalidGroupID
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	grants, err := s.sharedGrantsLocked(actorID, ownerUsername)
	if err != nil {
		return Grant{}, err
	}
	if !permissionAllows(grants.whole, PermissionControl) {
		return Grant{}, ErrPermissionDenied
	}
	return s.shareBookLocked(grants.ownerID, granteeUsername, permission, groupID)
}

func (s *Store) UnshareBookAs(actorID, ownerUsername, granteeUsername string) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	grants, err := s.sharedGrantsLocked(actorID, ownerUsername)
	if err != nil {
		return err
	}
	if !permissionAllows(grants.whole, PermissionControl) {
		return ErrPermissionDenied
	}
	return s.unshareBookLocked(grants.ownerID, strings.TrimSpace(granteeUsername))
}

// UnshareBookScopeAs revokes one scope of a shared book for a controller.
func (s *Store) UnshareBookScopeAs(actorID, ownerUsername, granteeUsername, groupID string) error {
	groupID = strings.TrimSpace(groupID)
	if groupID != "" && !registry.ValidID(groupID) {
		return ErrInvalidGroupID
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	grants, err := s.sharedGrantsLocked(actorID, ownerUsername)
	if err != nil {
		return err
	}
	if !permissionAllows(grants.whole, PermissionControl) {
		return ErrPermissionDenied
	}
	return s.unshareBookScopeLocked(grants.ownerID, strings.TrimSpace(granteeUsername), groupID)
}

// SharedBookGrants lists the grants on a shared book for a controller.
func (s *Store) SharedBookGrants(actorID, ownerUsername string) ([]Grant, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	grants, err := s.sharedGrantsLocked(actorID, ownerUsername)
	if err != nil {
		return nil, err
	}
	if !permissionAllows(grants.whole, PermissionControl) {
		return nil, ErrPermissionDenied
	}
	return s.grantsLocked(
		`SELECT u.username, g.permission, g.group_id, g.created_at FROM address_book_grants g
		 JOIN users u ON u.id = g.grantee_user_id
		 WHERE g.owner_user_id = ? ORDER BY u.username COLLATE NOCASE, g.group_id`,
		grants.ownerID,
	)
}

func validatePassword(password string) error {
	if len(password) < 8 || len(password) > 128 {
		return ErrWeakPassword
	}
	return nil
}

func hashPassword(password string) (string, error) {
	salt := make([]byte, saltBytes)
	if _, err := rand.Read(salt); err != nil {
		return "", err
	}
	key := pbkdf2SHA256([]byte(password), salt, passwordIteration, passwordKeyBytes)
	return fmt.Sprintf("pbkdf2-sha256$%d$%s$%s", passwordIteration,
		base64.RawStdEncoding.EncodeToString(salt),
		base64.RawStdEncoding.EncodeToString(key)), nil
}

func verifyPassword(encoded, password string) (bool, error) {
	parts := strings.Split(encoded, "$")
	if len(parts) != 4 || parts[0] != "pbkdf2-sha256" {
		return false, errors.New("unsupported password hash")
	}
	iterations, err := strconv.Atoi(parts[1])
	if err != nil || iterations <= 0 || iterations > 1_000_000 {
		return false, errors.New("invalid password hash")
	}
	salt, err := base64.RawStdEncoding.DecodeString(parts[2])
	if err != nil || len(salt) == 0 {
		return false, errors.New("invalid password salt")
	}
	want, err := base64.RawStdEncoding.DecodeString(parts[3])
	if err != nil || len(want) == 0 {
		return false, errors.New("invalid password hash")
	}
	got := pbkdf2SHA256([]byte(password), salt, iterations, len(want))
	return subtle.ConstantTimeCompare(got, want) == 1, nil
}

var (
	dummyOnce sync.Once
	dummyHash string
)

func verifyDummy(password string) {
	dummyOnce.Do(func() {
		salt := make([]byte, saltBytes)
		copy(salt, "chast-dummy-salt")
		key := pbkdf2SHA256([]byte("chast-dummy-password"), salt, passwordIteration, passwordKeyBytes)
		dummyHash = fmt.Sprintf("pbkdf2-sha256$%d$%s$%s", passwordIteration,
			base64.RawStdEncoding.EncodeToString(salt),
			base64.RawStdEncoding.EncodeToString(key))
	})
	_, _ = verifyPassword(dummyHash, password)
}

func pbkdf2SHA256(password, salt []byte, iterations, keyLen int) []byte {
	hashLen := sha256.Size
	blocks := (keyLen + hashLen - 1) / hashLen
	out := make([]byte, 0, blocks*hashLen)
	for block := 1; block <= blocks; block++ {
		mac := hmac.New(sha256.New, password)
		mac.Write(salt)
		mac.Write([]byte{byte(block >> 24), byte(block >> 16), byte(block >> 8), byte(block)})
		u := mac.Sum(nil)
		t := make([]byte, len(u))
		copy(t, u)
		for i := 1; i < iterations; i++ {
			mac.Reset()
			mac.Write(u)
			u = mac.Sum(nil)
			for j := range t {
				t[j] ^= u[j]
			}
		}
		out = append(out, t...)
	}
	return out[:keyLen]
}

func newToken() (string, error) {
	raw := make([]byte, tokenBytes)
	if _, err := rand.Read(raw); err != nil {
		return "", err
	}
	return base64.RawURLEncoding.EncodeToString(raw), nil
}

func newRandomHex(size int) (string, error) {
	raw := make([]byte, size)
	if _, err := rand.Read(raw); err != nil {
		return "", err
	}
	return hex.EncodeToString(raw), nil
}

func tokenHash(token string) string {
	sum := sha256.Sum256([]byte(token))
	return hex.EncodeToString(sum[:])
}

// newRecoveryCode returns a grouped base32 code such as ABCD-EFGH-IJKL-MNOP.
// Every hyphen-separated group is four characters so the code is easy to read
// off paper; normalizeRecoveryCode makes dashes and case optional at login.
func newRecoveryCode() (string, error) {
	raw := make([]byte, recoveryCodeBytes)
	if _, err := rand.Read(raw); err != nil {
		return "", fmt.Errorf("generate recovery code: %w", err)
	}
	encoded := totpBase32.EncodeToString(raw)
	var b strings.Builder
	for i := 0; i < len(encoded); i += recoveryCodeGroup {
		if i > 0 {
			b.WriteByte('-')
		}
		b.WriteString(encoded[i : i+recoveryCodeGroup])
	}
	return b.String(), nil
}

func normalizeRecoveryCode(code string) string {
	code = strings.ToUpper(code)
	var b strings.Builder
	for _, r := range code {
		if r == '-' || r == ' ' || r == '\t' || r == '\r' || r == '\n' {
			continue
		}
		b.WriteRune(r)
	}
	return b.String()
}

func recoveryCodeHash(code string) string {
	return tokenHash(normalizeRecoveryCode(code))
}

func normalizeText(value string, limit int) string {
	value = strings.TrimSpace(value)
	value = strings.Map(func(r rune) rune {
		if r < 0x20 || r == 0x7f {
			return -1
		}
		return r
	}, value)
	if runes := []rune(value); len(runes) > limit {
		value = string(runes[:limit])
	}
	return value
}

func normalizeTags(tags []string) []string {
	seen := make(map[string]struct{}, len(tags))
	out := make([]string, 0, len(tags))
	for _, tag := range tags {
		tag = normalizeText(tag, maxTag)
		if tag == "" {
			continue
		}
		if _, ok := seen[tag]; ok {
			continue
		}
		seen[tag] = struct{}{}
		out = append(out, tag)
		if len(out) == maxTags {
			break
		}
	}
	return out
}

func encodeTags(tags []string) string {
	if len(tags) == 0 {
		return ""
	}
	raw, err := json.Marshal(tags)
	if err != nil {
		return ""
	}
	return string(raw)
}

func decodeTags(raw string) []string {
	if raw == "" {
		return nil
	}
	var tags []string
	if err := json.Unmarshal([]byte(raw), &tags); err != nil {
		return nil
	}
	return tags
}

func unixMillis(t time.Time) int64 {
	if t.IsZero() {
		return 0
	}
	return t.UTC().UnixMilli()
}

func timeFromMillis(ms int64) time.Time {
	if ms == 0 {
		return time.Time{}
	}
	return time.UnixMilli(ms).UTC()
}
