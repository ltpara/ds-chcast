package controlrole

import (
	"crypto/ed25519"
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"errors"
	"strings"
)

// ReceiptAcknowledgement is the signed local handoff from the tunnel agent to
// the native journal writer. Its binary encoding is shared with the Windows
// host and deliberately contains no paths or native capabilities.
type ReceiptAcknowledgement struct {
	DeviceID     string
	PublicKey    ed25519.PublicKey
	Subject      string
	Revision     string
	PolicySerial uint64
	RuntimeID    string
	Sequence     uint64
	SourceHead   string
	State        string
	Digest       string
	ReportedAtMS int64
	Current      bool
}

const receiptAcknowledgementDomain = "chast-control-role-receipt-ack-v1\n"

func putU16(dst []byte, value int) ([]byte, error) {
	if value < 0 || value > 0xffff {
		return nil, errors.New("receipt acknowledgment field exceeds its bound")
	}
	var encoded [2]byte
	binary.LittleEndian.PutUint16(encoded[:], uint16(value))
	return append(dst, encoded[:]...), nil
}

func putText16(dst []byte, value string) ([]byte, error) {
	if strings.IndexByte(value, 0) >= 0 {
		return nil, errors.New("receipt acknowledgment contains NUL")
	}
	var err error
	dst, err = putU16(dst, len(value))
	if err != nil {
		return nil, err
	}
	return append(dst, value...), nil
}

func decodeReceiptHex(value string) ([]byte, error) {
	if len(value) != 64 || strings.ToLower(value) != value {
		return nil, errors.New("receipt acknowledgment digest is not canonical SHA-256 hex")
	}
	return hex.DecodeString(value)
}

// ReceiptAcknowledgementPayload returns the canonical CRA1 bytes that are
// signed and placed in the shared protected spool.
func ReceiptAcknowledgementPayload(ack ReceiptAcknowledgement) ([]byte, error) {
	if ack.DeviceID == "" || len(ack.DeviceID) > 128 || len(ack.PublicKey) != ed25519.PublicKeySize ||
		ack.Subject == "" || len(ack.Subject) > 128 || ack.PolicySerial == 0 ||
		len(ack.RuntimeID) != 32 || len(ack.SourceHead) != 64 || ack.Sequence == 0 || ack.ReportedAtMS <= 0 {
		return nil, errors.New("receipt acknowledgment identity, source point or timestamp is invalid")
	}
	if _, err := decodeReceiptHex(ack.Revision); err != nil {
		return nil, errors.New("receipt acknowledgment revision is invalid")
	}
	sourceHead, err := decodeReceiptHex(ack.SourceHead)
	if err != nil {
		return nil, errors.New("receipt acknowledgment source head is invalid")
	}
	digest, err := decodeReceiptHex(ack.Digest)
	if err != nil {
		return nil, errors.New("receipt acknowledgment receipt digest is invalid")
	}
	if ack.State != "applied" && ack.State != "cleanup_pending" && ack.State != "complete" {
		return nil, errors.New("receipt acknowledgment state is invalid")
	}
	revision, _ := decodeReceiptHex(ack.Revision)
	body := []byte{'C', 'R', 'A', '1'}
	if body, err = putText16(body, ack.DeviceID); err != nil {
		return nil, err
	}
	body = append(body, ack.PublicKey...)
	if body, err = putText16(body, ack.Subject); err != nil {
		return nil, err
	}
	body = append(body, revision...)
	var number [8]byte
	binary.LittleEndian.PutUint64(number[:], ack.PolicySerial)
	body = append(body, number[:]...)
	body = append(body, ack.RuntimeID...)
	binary.LittleEndian.PutUint64(number[:], ack.Sequence)
	body = append(body, number[:]...)
	body = append(body, sourceHead...)
	switch ack.State {
	case "applied":
		body = append(body, 1)
	case "cleanup_pending":
		body = append(body, 2)
	case "complete":
		body = append(body, 3)
	}
	body = append(body, digest...)
	binary.LittleEndian.PutUint64(number[:], uint64(ack.ReportedAtMS))
	body = append(body, number[:]...)
	if ack.Current {
		body = append(body, 1)
	} else {
		body = append(body, 0)
	}
	return body, nil
}

// SignReceiptAcknowledgement emits the exact binary handoff consumed by the
// native journal writer. Ed25519 signatures are deterministic, so retries
// produce byte-identical files.
func SignReceiptAcknowledgement(ack ReceiptAcknowledgement, privateKey ed25519.PrivateKey) ([]byte, string, error) {
	if len(privateKey) != ed25519.PrivateKeySize || !ed25519.PublicKey(privateKey.Public().(ed25519.PublicKey)).Equal(ack.PublicKey) {
		return nil, "", errors.New("receipt acknowledgment signer does not match the device key")
	}
	body, err := ReceiptAcknowledgementPayload(ack)
	if err != nil {
		return nil, "", err
	}
	message := append([]byte(receiptAcknowledgementDomain), body...)
	signature := ed25519.Sign(privateKey, message)
	encoded := append(body, signature...)
	keyDigest := sha256.Sum256(ack.PublicKey)
	return encoded, hex.EncodeToString(keyDigest[:]), nil
}
