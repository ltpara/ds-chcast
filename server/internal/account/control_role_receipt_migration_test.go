package account

import (
	"database/sql"
	"path/filepath"
	"testing"

	"github.com/ltpara/ds-chcast/server/internal/dbmetric"
	"github.com/ltpara/ds-chcast/server/internal/pgtest"
	"github.com/ltpara/ds-chcast/server/internal/schemamig"
)

func TestControlRoleReceiptMigrationV39(t *testing.T) {
	db, err := sql.Open("sqlite", filepath.Join(t.TempDir(), "v38.db"))
	if err != nil {
		t.Fatal(err)
	}
	defer db.Close()
	db.SetMaxOpenConns(1)
	testControlRoleReceiptMigrationV39(t, db, accountMigrations)
}

func TestPostgresControlRoleReceiptMigrationV39(t *testing.T) {
	db, err := dbmetric.OpenPostgres("control-role-receipt-migration", pgtest.Schema(t))
	if err != nil {
		t.Fatal(err)
	}
	defer db.Close()
	testControlRoleReceiptMigrationV39(t, db, accountPostgresMigrations)
}

func testControlRoleReceiptMigrationV39(t *testing.T, db *sql.DB, migrations []schemamig.Migration) {
	t.Helper()
	if _, err := schemamig.Run(db, "schema_migrations", migrations[:38]); err != nil {
		t.Fatalf("create v38 schema: %v", err)
	}
	const seed = `INSERT INTO control_role_receipts
		(peer_id,reporter_key,runtime_id,subject,sequence,serial,revision,digest,receipt_json,reported_at)
		VALUES(?,?,?,?,?,?,?,?,?,?)`
	args := []any{"eastbox", "device-key", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "alice", 7, 4, "old-revision", "old-digest", `{}`, int64(100)}
	if _, err := db.Exec(seed, args...); err != nil {
		t.Fatalf("seed v38 receipt: %v", err)
	}
	// Simulate a process stopping after Apply committed but before schemamig
	// recorded v39. The next startup must safely apply the migration again.
	if err := applyControlRoleReceiptPolicyIdentity(db); err != nil {
		t.Fatalf("apply v39 before migration record: %v", err)
	}
	version, err := schemamig.Run(db, "schema_migrations", migrations)
	if err != nil || version != 39 {
		t.Fatalf("upgrade v38 schema: version %d, %v", version, err)
	}
	var gotDigest, gotJSON string
	var gotSerial, gotReported int64
	if err := db.QueryRow(`SELECT digest,receipt_json,serial,reported_at FROM control_role_receipts
		WHERE peer_id=? AND reporter_key=? AND runtime_id=? AND subject=? AND sequence=?`,
		"eastbox", "device-key", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "alice", 7).
		Scan(&gotDigest, &gotJSON, &gotSerial, &gotReported); err != nil {
		t.Fatalf("read migrated v38 receipt: %v", err)
	}
	if gotDigest != "old-digest" || gotJSON != `{}` || gotSerial != 4 || gotReported != 100 {
		t.Fatalf("migration changed stored receipt: digest=%q json=%q serial=%d reported=%d", gotDigest, gotJSON, gotSerial, gotReported)
	}
	args[5], args[6], args[7] = int64(5), "new-revision", "new-digest"
	if _, err := db.Exec(seed, args...); err != nil {
		t.Fatalf("expanded key rejected another policy version: %v", err)
	}
	if _, err := db.Exec(seed, args...); err == nil {
		t.Fatal("expanded key accepted a duplicate policy version")
	}
	// The migration may be retried if schema application succeeded but writing
	// its version record did not. Rebuilding must preserve both rows.
	if err := applyControlRoleReceiptPolicyIdentity(db); err != nil {
		t.Fatalf("retry v39 migration: %v", err)
	}
	var count int
	if err := db.QueryRow(`SELECT COUNT(*) FROM control_role_receipts`).Scan(&count); err != nil || count != 2 {
		t.Fatalf("retry lost migrated receipts: count=%d err=%v", count, err)
	}
}
