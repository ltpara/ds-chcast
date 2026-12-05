package identity

import (
	"crypto/ed25519"
	"testing"
)

func TestHostControlSubscriptionBindsBothCursors(t *testing.T) {
	key := PrivateKeyFromSecret("control subscription test secret")
	public := key.Public().(ed25519.PublicKey)
	signature := Sign(key, HostEventsControlSubscribeMessage("devbox", 3, 7, 100))
	if !Verify(public, HostEventsControlSubscribeMessage("devbox", 3, 7, 100), signature) {
		t.Fatal("correct v2 subscription rejected")
	}
	for _, changed := range [][]byte{
		HostEventsSubscribeMessage("devbox", 3, 100),
		HostEventsControlSubscribeMessage("otherbox", 3, 7, 100),
		HostEventsControlSubscribeMessage("devbox", 4, 7, 100),
		HostEventsControlSubscribeMessage("devbox", 3, 8, 100),
		HostEventsControlSubscribeMessage("devbox", 3, 7, 101),
	} {
		if Verify(public, changed, signature) {
			t.Fatal("subscription signature crossed host/cursor/time/domain boundary")
		}
	}
}
