package account

import (
	"database/sql"
	"errors"
	"path/filepath"
	"testing"

	"github.com/ltpara/ds-chcast/server/internal/dbmetric"
	"github.com/ltpara/ds-chcast/server/internal/pgtest"
	"github.com/ltpara/ds-chcast/server/internal/schemamig"
)

func TestMigration36ControlRoleRecovery(t *testing.T) {
	path := filepath.Join(t.TempDir(), "v35.db")
	db, err := sql.Open("sqlite", path)
	if err != nil {
		t.Fatal(err)
	}
	defer db.Close()
	if _, err := schemamig.Run(db, "schema_migrations", accountMigrations[:35]); err != nil {
		t.Fatal(err)
	}
	testMigration36ControlRoleRecovery(t, db, func() (*Store, error) { return Open(path) })
}

func TestPostgresMigration36ControlRoleRecovery(t *testing.T) {
	dsn := pgtest.Schema(t)
	db, err := dbmetric.OpenPostgres("control-recovery-migration", dsn)
	if err != nil {
		t.Fatal(err)
	}
	defer db.Close()
	if _, err := schemamig.RunPostgres(db, "schema_migrations", accountPostgresMigrations[:35]); err != nil {
		t.Fatal(err)
	}
	testMigration36ControlRoleRecovery(t, db, func() (*Store, error) { return OpenPostgres(dsn) })
}

func testMigration36ControlRoleRecovery(t *testing.T, db *sql.DB, open func() (*Store, error)) {
	t.Helper()
	// The shared materializer now prepares the guard on fresh upgrades;
	// remove it to reproduce the schema shipped by the previous v35 binary.
	if _, err := db.Exec(`DROP TABLE control_role_host_recovery`); err != nil {
		t.Fatal(err)
	}
	store, err := open()
	if err != nil {
		t.Fatal(err)
	}
	defer store.Close()
	var version int
	if err := store.db.QueryRow(`SELECT MAX(version) FROM schema_migrations`).Scan(&version); err != nil || version != accountSchemaVersion {
		t.Fatalf("v35 upgrade did not reach v%d: %d %v", accountSchemaVersion, version, err)
	}
	if err := store.ObserveControlRoleHostPolicySerial("lostbox", 7); !errors.Is(err, ErrControlRoleRecoveryRequired) {
		t.Fatalf("v35 upgrade did not create a usable persistent guard: %v", err)
	}
	other, err := open()
	if err != nil {
		t.Fatal(err)
	}
	defer other.Close()
	if err := other.CheckControlRoleHostRecovery("lostbox"); !errors.Is(err, ErrControlRoleRecoveryRequired) {
		t.Fatalf("another instance lost migrated recovery isolation: %v", err)
	}
}
