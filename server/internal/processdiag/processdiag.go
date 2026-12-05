// Package processdiag provides opt-in, local Windows debugger evidence. It
// never changes the viewer's close implementation or uploads diagnostic data.
package processdiag

import (
	"context"
	"errors"
	"time"
)

var ErrUnsupported = errors.New("process diagnostics require Windows x64")

type Options struct {
	OutputDir string
	// Dumps include stack memory and may contain secrets. The default only
	// records exception metadata; callers must explicitly opt in to dumps.
	// While the observer is attached Windows does not run WER, LocalDumps or
	// the target's unhandled-exception filter: without CaptureDump a crash
	// leaves only the exception code, address and module offset.
	CaptureDump bool
	// ResumeSuspendedTarget declares that the caller created the target with
	// CREATE_SUSPENDED and that it still has only its initial thread. The
	// observer resumes that thread once, after the debug port is attached,
	// so exceptions raised during start-up are observed as well.
	ResumeSuspendedTarget bool
}

type Exception struct {
	Time         time.Time `json:"time"`
	ThreadID     uint32    `json:"thread_id"`
	Code         string    `json:"code"`
	Address      string    `json:"address"`
	Module       string    `json:"module,omitempty"`
	ModuleOffset string    `json:"module_offset,omitempty"`
	FirstChance  bool      `json:"first_chance"`
	Dump         string    `json:"dump,omitempty"`
	DumpError    string    `json:"dump_error,omitempty"`
}

type Report struct {
	Version            int         `json:"version"`
	PID                uint32      `json:"pid"`
	Executable         string      `json:"executable"`
	ExecutableSHA256   string      `json:"executable_sha256"`
	ProcessCreatedAt   time.Time   `json:"process_created_at"`
	AttachedAt         time.Time   `json:"attached_at"`
	EndedAt            *time.Time  `json:"ended_at,omitempty"`
	State              string      `json:"state"`
	CaptureDump        bool        `json:"capture_dump"`
	ExitCode           *uint32     `json:"exit_code_unsigned,omitempty"`
	ExitCodeHex        string      `json:"exit_code_hex,omitempty"`
	Exceptions         []Exception `json:"exceptions"`
	DroppedFirstChance int         `json:"dropped_first_chance"`
	// Debug-string and MSVC thread-naming first-chance notifications are
	// counted here instead of being recorded as exceptions.
	SuppressedNotifications int `json:"suppressed_debug_notifications"`
	// LoaderBreakpoint reports that the loader's start-up breakpoint of a
	// target attached while suspended was passed through unrecorded.
	LoaderBreakpoint bool `json:"loader_breakpoint,omitempty"`
	// Intermediate saves that failed even after retrying. Observation
	// continues; a later successful save carries these fields.
	SaveFailures  int    `json:"save_failures,omitempty"`
	LastSaveError string `json:"last_save_error,omitempty"`
	Error         string `json:"error,omitempty"`
}

// Session owns only the observer. Close detaches and resumes the target; it
// does not terminate the viewer or its tunnel/server children.
type Session struct {
	Directory string
	Path      string
	cancel    context.CancelFunc
	done      chan struct{}
	err       error
}

func (s *Session) Wait(ctx context.Context) error {
	select {
	case <-s.done:
		return s.err
	case <-ctx.Done():
		return ctx.Err()
	}
}

func (s *Session) Close() error {
	s.cancel()
	<-s.done
	return s.err
}
