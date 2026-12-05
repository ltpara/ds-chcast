package controlrole

import (
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func TestStrictControlRoleSettings(t *testing.T) {
	for _, input := range []string{
		`null`, `[]`, `{"input":"enable","input":"disable"}`, `{"unknown":"enable"}`,
		`{"input":"forced"}`, `{"input":true}`, `{"input":null}`, `{"input":"inherit"} {}`,
	} {
		var settings Settings
		if err := json.Unmarshal([]byte(input), &settings); err == nil {
			t.Fatalf("accepted ambiguous/unsupported settings %s: %v", input, err)
		}
		if err := settings.UnmarshalJSON([]byte(input)); !errors.Is(err, ErrInvalid) {
			t.Fatalf("strict parser did not classify invalid settings %s: %v", input, err)
		}
	}
	var settings Settings
	if err := json.Unmarshal([]byte(`{"input":"inherit","audio":"enable","clipboard":"disable"}`), &settings); err != nil {
		t.Fatal(err)
	}
	copy, err := Normalize(settings)
	if err != nil {
		t.Fatal(err)
	}
	copy["input"] = Enable
	if settings["input"] != Inherit {
		t.Fatal("normalizing mutated the caller's map")
	}
}

func TestControlRoleDisablePriorityAndHardCeilings(t *testing.T) {
	roles := []Role{
		{ID: "parent", Revision: "p1", Settings: Settings{"input": Disable, "audio": Enable}},
		{ID: "child", Revision: "c1", ParentID: "parent", Settings: Settings{"input": Enable}},
		{ID: "other", Revision: "o1", Settings: Settings{"input": Disable, "audio": Enable, "clipboard": Enable}},
	}
	full := Limits{Host: KnownMask, Consent: KnownMask}
	result, err := Resolve(roles, []string{"child"}, 0, full)
	if err != nil || result.Permissions != 5 {
		t.Fatalf("explicit child state and inherited audio: %+v, %v", result, err)
	}
	result, err = Resolve(roles, []string{"other", "child"}, 1, full)
	if err != nil || result.Permissions != 6 {
		t.Fatalf("cross-role disable must win: %+v, %v", result, err)
	}
	zero, three, four := uint32(0), uint32(3), uint32(4)
	for _, limits := range []Limits{
		{Account: &zero, Host: KnownMask, Consent: KnownMask},
		{Account: &three, Device: &four, Host: KnownMask, Consent: KnownMask},
		{Host: 0, Consent: KnownMask},
		{Host: KnownMask, Consent: 0},
	} {
		result, err := Resolve(roles, []string{"child"}, KnownMask, limits)
		if err != nil || result.Permissions != 0 {
			t.Fatalf("enable escaped hard/consent limit: %+v, %v", result, err)
		}
	}
	result, err = Resolve(nil, nil, 0x3000, full)
	if err != nil || result.Permissions != 0 {
		t.Fatalf("input-dependent actions survived absent input: %+v %v", result, err)
	}
	result, err = Resolve(nil, nil, 7, full)
	if err != nil || result.Permissions != 7 {
		t.Fatalf("absent roles changed preferences: %+v %v", result, err)
	}
}

func TestControlRoleGraphValidation(t *testing.T) {
	for _, roles := range [][]Role{
		{{ID: "a", Revision: "1", ParentID: "a"}},
		{{ID: "a", Revision: "1", ParentID: "b"}, {ID: "b", Revision: "1", ParentID: "a"}},
		{{ID: "a", Revision: "1", ParentID: "missing"}},
		{{ID: "a", Revision: "1"}, {ID: "a", Revision: "2"}},
		{{ID: "a", Revision: ""}},
	} {
		if _, err := Resolve(roles, nil, 0, Limits{}); !errors.Is(err, ErrInvalid) {
			t.Fatalf("invalid graph accepted: %+v %v", roles, err)
		}
	}
	roles := []Role{}
	for i := 0; i <= MaxParentDepth; i++ {
		parent := ""
		if i > 0 {
			parent = fmt.Sprintf("role-%d", i-1)
		}
		roles = append(roles, Role{ID: fmt.Sprintf("role-%d", i), Revision: "1", ParentID: parent})
	}
	if _, err := Resolve(roles, nil, 0, Limits{}); !errors.Is(err, ErrInvalid) {
		t.Fatal("excessive parent chain accepted")
	}
	roles = []Role{{ID: "a", Revision: "1"}}
	for _, bindings := range [][]string{{"missing"}, {"a", "a"}} {
		if _, err := Resolve(roles, bindings, 0, Limits{}); !errors.Is(err, ErrInvalid) {
			t.Fatalf("invalid binding accepted %v", bindings)
		}
	}
	if _, err := Resolve(nil, nil, 0x40, Limits{}); !errors.Is(err, ErrInvalid) {
		t.Fatal("reserved permission bit accepted")
	}
}

func TestControlRoleSnapshotDeterminismAndParentInvalidation(t *testing.T) {
	roles := []Role{{ID: "parent", Revision: "p1", Settings: Settings{"audio": Enable}}, {ID: "child", Revision: "c1", ParentID: "parent"},
		{ID: "other", Revision: "o1", Settings: Settings{"input": Disable}}}
	limits := Limits{Host: KnownMask, Consent: KnownMask}
	one, err := Resolve(roles, []string{"child", "other"}, 1, limits)
	if err != nil {
		t.Fatal(err)
	}
	two, err := Resolve([]Role{roles[2], roles[1], roles[0]}, []string{"other", "child"}, 1, limits)
	if err != nil {
		t.Fatal(err)
	}
	a, _ := json.Marshal(one)
	b, _ := json.Marshal(two)
	if string(a) != string(b) {
		t.Fatal("database return order changes effective snapshot")
	}
	roles[0].Revision = "p2"
	changed, err := Resolve(roles, []string{"child", "other"}, 1, limits)
	if err != nil || changed.Digest == one.Digest {
		t.Fatal("parent revision did not invalidate snapshot")
	}
	roles[1].Revision = "recreated-incarnation"
	changed2, err := Resolve(roles, []string{"child", "other"}, 1, limits)
	if err != nil || changed2.Digest == changed.Digest {
		t.Fatal("role incarnation did not invalidate snapshot")
	}
}

func TestControlRoleCatalogMatchesNativePermissionContract(t *testing.T) {
	data, err := os.ReadFile(filepath.Join("..", "..", "..", "include", "chast", "protocol.h"))
	if err != nil {
		t.Fatal(err)
	}
	nativeNames := map[string]string{"input": "Input", "clipboard": "Clipboard", "audio": "Audio", "file_transfer": "FileTransfer",
		"microphone": "Microphone", "privacy_mode": "PrivacyMode", "port_forward": "PortForward", "terminal": "Terminal", "record": "Record",
		"camera": "Camera", "restart": "Restart", "block_input": "BlockInput", "os_login": "OsLogin", "session_select": "SessionSelect", "remote_config": "RemoteConfig"}
	mask := uint32(0)
	for _, definition := range Catalog() {
		line := fmt.Sprintf("kPermission%s = 0x%04X,", nativeNames[definition.Key], definition.Permission)
		if !strings.Contains(string(data), line) {
			t.Fatalf("capability disagrees with native protocol: %s", line)
		}
		mask |= definition.Permission
	}
	if mask != KnownMask {
		t.Fatal("catalog does not cover the declared protocol mask")
	}
}
