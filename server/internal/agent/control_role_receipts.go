package agent

import (
	"context"
	"crypto/ed25519"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log/slog"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"strings"
	"time"

	"github.com/ltpara/ds-chcast/server/internal/controlrole"
	"github.com/ltpara/ds-chcast/server/internal/identity"
)

const (
	controlRoleReceiptInterval = 2 * time.Second
	controlRoleReceiptBatch    = 100
	maxControlRoleReceiptBytes = 1 << 20
)

type controlRoleReceiptSpool struct {
	dir        string
	hostID     string
	priv       ed25519.PrivateKey
	api        *apiClient
	log        *slog.Logger
	lastFailed string
}

func (h *HostAgent) controlRoleReceiptSpoolLoop(dir string) {
	spool := &controlRoleReceiptSpool{
		dir:    dir,
		hostID: h.cfg.ID,
		priv:   h.priv,
		api:    h.api,
		log:    h.log.With("component", "control-role-receipt-spool"),
	}
	ticker := time.NewTicker(controlRoleReceiptInterval)
	defer ticker.Stop()
	for {
		spool.drain(h.ctx)
		select {
		case <-h.ctx.Done():
			return
		case <-ticker.C:
		}
	}
}

func (sp *controlRoleReceiptSpool) drain(ctx context.Context) {
	entries, err := os.ReadDir(sp.dir)
	if err != nil {
		if !errors.Is(err, os.ErrNotExist) {
			sp.report(err)
		}
		return
	}
	forwarded := 0
	for _, entry := range entries {
		if ctx.Err() != nil || forwarded >= controlRoleReceiptBatch {
			return
		}
		name := entry.Name()
		if !validControlRoleReceiptFileName(name) || entry.IsDir() {
			continue
		}
		path := filepath.Join(sp.dir, name)
		data, err := readControlRoleReceiptFile(path)
		if err != nil {
			sp.report(fmt.Errorf("read %s: %w", name, err))
			continue
		}
		var receipt controlrole.Receipt
		if err := json.Unmarshal(data, &receipt); err != nil {
			sp.report(fmt.Errorf("decode %s: %w", name, err))
			continue
		}
		canonical, err := controlrole.CanonicalReceipt(receipt)
		if err != nil || string(canonical) != string(data) {
			if err == nil {
				err = errors.New("receipt snapshot is not canonical")
			}
			sp.report(fmt.Errorf("validate %s: %w", name, err))
			continue
		}
		digest, err := controlrole.ReceiptDigest(receipt)
		if err != nil || name != digest+".json" {
			if err == nil {
				err = errors.New("receipt filename does not match its digest")
			}
			sp.report(fmt.Errorf("validate %s: %w", name, err))
			continue
		}
		acknowledgement, ackName, err := sp.forwardAcknowledgement(ctx, receipt, canonical)
		if err != nil {
			sp.report(fmt.Errorf("forward %s: %w", name, err))
			return
		}
		if err := writeControlRoleReceiptAcknowledgement(filepath.Join(sp.dir, ackName), acknowledgement); err != nil {
			sp.report(fmt.Errorf("publish acknowledgment for %s: %w", name, err))
			return
		}
		// Each immutable snapshot has its own file. A concurrently published
		// receipt therefore cannot be removed by acknowledging this one.
		if err := os.Remove(path); err != nil && !errors.Is(err, os.ErrNotExist) {
			sp.report(fmt.Errorf("remove acknowledged %s: %w", name, err))
			return
		}
		forwarded++
		sp.lastFailed = ""
	}
}

func validControlRoleReceiptFileName(name string) bool {
	if len(name) != 69 || !strings.HasSuffix(name, ".json") {
		return false
	}
	_, err := hex.DecodeString(name[:64])
	return err == nil && strings.ToLower(name[:64]) == name[:64]
}

func readControlRoleReceiptFile(path string) ([]byte, error) {
	file, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	defer file.Close()
	info, err := file.Stat()
	if err != nil {
		return nil, err
	}
	if !info.Mode().IsRegular() || info.Size() <= 0 || info.Size() > maxControlRoleReceiptBytes {
		return nil, errors.New("receipt snapshot is not a bounded regular file")
	}
	data := make([]byte, info.Size())
	if _, err := io.ReadFull(file, data); err != nil {
		return nil, err
	}
	var extra [1]byte
	if n, err := file.Read(extra[:]); n != 0 || !errors.Is(err, io.EOF) {
		return nil, errors.New("receipt snapshot changed while being read")
	}
	return data, nil
}

func (sp *controlRoleReceiptSpool) forwardAcknowledgement(ctx context.Context, receipt controlrole.Receipt, canonical []byte) ([]byte, string, error) {
	digest, err := controlrole.ReceiptDigest(receipt)
	if err != nil {
		return nil, "", err
	}
	timestamp := time.Now().Unix()
	request := struct {
		Receipt   controlrole.Receipt `json:"receipt"`
		Timestamp int64               `json:"timestamp"`
		Signature string              `json:"signature"`
	}{
		Receipt:   receipt,
		Timestamp: timestamp,
		Signature: identity.Sign(sp.priv, identity.HostControlRoleReceiptMessage(sp.hostID, canonical, timestamp)),
	}
	body, err := json.Marshal(request)
	if err != nil {
		return nil, "", err
	}
	var acknowledgement struct {
		Subject      string `json:"subject"`
		Revision     string `json:"revision"`
		PolicySerial uint64 `json:"policy_serial"`
		RuntimeID    string `json:"runtime_id"`
		Sequence     uint64 `json:"sequence"`
		SourceHead   string `json:"source_head"`
		State        string `json:"state"`
		Digest       string `json:"digest"`
		ReportedAtMS int64  `json:"reported_at_ms"`
		Current      bool   `json:"current"`
	}
	if err := sp.api.do(ctx, http.MethodPost,
		"/v1/hosts/"+url.PathEscape(sp.hostID)+"/control-role/receipt", body, &acknowledgement); err != nil {
		return nil, "", err
	}
	if acknowledgement.Subject != receipt.Subject || acknowledgement.Revision != receipt.Revision ||
		acknowledgement.PolicySerial != receipt.PolicySerial || acknowledgement.RuntimeID != receipt.RuntimeID ||
		acknowledgement.Sequence != receipt.Sequence || acknowledgement.SourceHead != receipt.SourceHead ||
		acknowledgement.State != receipt.State || acknowledgement.Digest != digest {
		return nil, "", errors.New("server acknowledgment does not match the submitted control receipt")
	}
	if acknowledgement.ReportedAtMS <= 0 {
		return nil, "", errors.New("server acknowledgment has no persisted report timestamp")
	}
	acknowledgementBytes, keyFingerprint, err := controlrole.SignReceiptAcknowledgement(controlrole.ReceiptAcknowledgement{
		DeviceID: sp.hostID, PublicKey: sp.priv.Public().(ed25519.PublicKey),
		Subject: receipt.Subject, Revision: receipt.Revision, PolicySerial: receipt.PolicySerial,
		RuntimeID: receipt.RuntimeID, Sequence: receipt.Sequence, SourceHead: receipt.SourceHead,
		State: receipt.State, Digest: digest, ReportedAtMS: acknowledgement.ReportedAtMS,
		Current: acknowledgement.Current,
	}, sp.priv)
	if err != nil {
		return nil, "", err
	}
	return acknowledgementBytes, digest + "." + keyFingerprint + ".ack", nil
}

func writeControlRoleReceiptAcknowledgement(path string, contents []byte) error {
	if len(contents) < 4+64 || len(contents) > 4096 {
		return errors.New("receipt acknowledgment is outside its size bound")
	}
	if existing, err := os.ReadFile(path); err == nil {
		if string(existing) != string(contents) {
			return errors.New("existing receipt acknowledgment has conflicting bytes")
		}
		return nil
	} else if !errors.Is(err, os.ErrNotExist) {
		return err
	}
	temporary, err := os.CreateTemp(filepath.Dir(path), ".receipt-ack-*.tmp")
	if err != nil {
		return err
	}
	temporaryPath := temporary.Name()
	defer os.Remove(temporaryPath)
	if err := temporary.Chmod(0600); err != nil {
		_ = temporary.Close()
		return err
	}
	if _, err := temporary.Write(contents); err != nil {
		_ = temporary.Close()
		return err
	}
	if err := temporary.Sync(); err != nil {
		_ = temporary.Close()
		return err
	}
	if err := temporary.Close(); err != nil {
		return err
	}
	if err := os.Rename(temporaryPath, path); err != nil {
		if existing, readErr := os.ReadFile(path); readErr == nil && string(existing) == string(contents) {
			return nil
		}
		return err
	}
	return nil
}

func (sp *controlRoleReceiptSpool) report(err error) {
	text := err.Error()
	if text == sp.lastFailed {
		sp.log.Debug("control role receipt spool retry", "error", err)
		return
	}
	sp.lastFailed = text
	sp.log.Warn("control role receipt spool", "error", err)
}
