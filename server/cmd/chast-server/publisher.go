package main

import (
	"errors"
	"fmt"
	"strings"

	"github.com/ltpara/ds-chcast/server/internal/identity"
	"github.com/ltpara/ds-chcast/server/internal/software"
)

// verifySoftwarePublisher checks the hosted release's .pubsig sidecar against
// the pinned rotation set. The sidecar names its signer, so a key id outside
// the set fails closed even while the previous key is still trusted.
func verifySoftwarePublisher(keys []identity.PublisherKey, dir, name, version,
	downloadURL, digest string, size int64) (keyID, signature string, err error) {
	sidecar, err := software.LoadPublisherSignature(dir, name)
	if err != nil {
		return "", "", err
	}
	for _, key := range keys {
		if !strings.EqualFold(sidecar.KeyID, key.KeyID) {
			continue
		}
		message := identity.PublisherSoftwareMessage(key.KeyID, version, downloadURL, digest, size)
		if !identity.Verify(key.Public, message, sidecar.Signature) {
			return "", "", errors.New("publisher signature was not accepted")
		}
		return key.KeyID, sidecar.Signature, nil
	}
	return "", "", fmt.Errorf("sidecar key id %q does not match any pinned key", sidecar.KeyID)
}
