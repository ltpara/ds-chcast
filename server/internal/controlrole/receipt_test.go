package controlrole

import (
	"encoding/json"
	"strings"
	"testing"
)

func TestControlReceiptOriginalObligations(t *testing.T) {
	receipt := Receipt{Version: 1, Subject: "alice", Revision: strings.Repeat("a", 64), PolicySerial: 17,
		RuntimeID: strings.Repeat("b", 32), Sequence: 2, SourceHead: strings.Repeat("c", 64), State: "cleanup_pending",
		Resources: []ReceiptResource{{Session: strings.Repeat("d", 32), Revision: strings.Repeat("e", 64), PolicySerial: 16,
			ID: 65, Kind: 8, State: "pending", EvidenceDigest: strings.Repeat("f", 64), Error: "original read is in flight"}}}
	encoded, err := CanonicalReceipt(receipt)
	if err != nil {
		t.Fatal(err)
	}
	var decoded Receipt
	if err := json.Unmarshal(encoded, &decoded); err != nil {
		t.Fatal(err)
	}
	one, _ := ReceiptDigest(receipt)
	two, _ := ReceiptDigest(decoded)
	if one != two {
		t.Fatal("receipt changed on round trip")
	}
	for name, change := range map[string]func(*Receipt){
		"fake completion":     func(r *Receipt) { r.State = "complete" },
		"unknown state":       func(r *Receipt) { r.State = "delivered" },
		"later source serial": func(r *Receipt) { r.Resources[0].PolicySerial = 18 },
		"duplicate original":  func(r *Receipt) { r.Resources = append(r.Resources, r.Resources[0]) },
		"verified with error": func(r *Receipt) { r.Resources[0].State = "verified" },
		"nul identity":        func(r *Receipt) { r.Subject += "\x00" },
		"missing source":      func(r *Receipt) { r.SourceHead = "" },
		"missing revision":    func(r *Receipt) { r.Resources[0].Revision = "" },
	} {
		t.Run(name, func(t *testing.T) {
			copy := receipt
			copy.Resources = append([]ReceiptResource{}, receipt.Resources...)
			change(&copy)
			if _, err := CanonicalReceipt(copy); err == nil {
				t.Fatal("accepted contradictory or incomplete receipt")
			}
		})
	}
	receipt.State = "complete"
	receipt.Resources[0].State = "verified"
	receipt.Resources[0].Error = ""
	if _, err := CanonicalReceipt(receipt); err != nil {
		t.Fatal(err)
	}
}
