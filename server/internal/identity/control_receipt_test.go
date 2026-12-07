package identity

import (
	"crypto/ed25519"
	"testing"
)

func TestControlReceiptSignatureDomain(t *testing.T) {
	key := PrivateKeyFromSecret("control receipt test")
	public := key.Public().(ed25519.PublicKey)
	data := []byte(`{"subject":"alice","sequence":1}`)
	signature := Sign(key, HostControlRoleReceiptMessage("host", data, 100))
	if !Verify(public, HostControlRoleReceiptMessage("host", data, 100), signature) {
		t.Fatal("correct receipt refused")
	}
	for _, message := range [][]byte{
		HostControlRoleReceiptMessage("other", data, 100), HostControlRoleReceiptMessage("host", data, 101),
		HostControlRoleReceiptMessage("host", []byte(`{"subject":"bob","sequence":1}`), 100),
		HostClientStrategyReceiptMessage("host", data, 100), HostEventsControlSubscribeMessage("host", 1, 2, 100),
	} {
		if Verify(public, message, signature) {
			t.Fatal("receipt crossed host, payload, time or signature domain")
		}
	}
}
