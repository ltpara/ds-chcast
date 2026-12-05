// Command chast-diagnose attaches an opt-in local observer to one existing
// Windows viewer PID. It does not launch, terminate or upload the viewer.
package main

import (
	"context"
	"flag"
	"fmt"
	"os"
	"os/signal"
	"time"

	"github.com/ltpara/ds-chcast/server/internal/processdiag"
)

func run() error {
	pid := flag.Uint("pid", 0, "exact PID to observe")
	output := flag.String("out", "", "local diagnostics output directory")
	dump := flag.Bool("dump", false, "explicitly allow local small crash dumps (may contain stack secrets)")
	timeout := flag.Duration("timeout", 30*time.Minute, "detach after this duration; never terminate the target")
	flag.Parse()
	if *pid == 0 || uint64(*pid) > uint64(^uint32(0)) || *output == "" || *timeout <= 0 || flag.NArg() != 0 {
		return fmt.Errorf("use --pid <PID> --out <directory> [--dump] [--timeout <duration>]")
	}
	ctx, cancel := signal.NotifyContext(context.Background(), os.Interrupt)
	defer cancel()
	ctx, deadlineCancel := context.WithTimeout(ctx, *timeout)
	defer deadlineCancel()
	session, err := processdiag.Attach(ctx, uint32(*pid), processdiag.Options{OutputDir: *output, CaptureDump: *dump})
	if err != nil {
		return err
	}
	fmt.Printf("Observing PID %d; local evidence: %s\n", *pid, session.Path)
	if *dump {
		fmt.Println("Small dumps are enabled and remain in the protected local diagnostics directory.")
	} else {
		// While a debugger is attached Windows skips WER, LocalDumps and the
		// viewer's own crash handler; nothing else will capture a dump.
		fmt.Fprintln(os.Stderr, "Warning: without --dump a crash records only the exception code, address and module offset;"+
			" WER and LocalDumps do not run while the observer is attached.")
	}
	// Cancellation detaches inside the observer. Wait for that final state
	// before returning so the terminal's exit cannot strand a debug event.
	return session.Wait(context.Background())
}

func main() {
	if err := run(); err != nil {
		fmt.Fprintln(os.Stderr, "chast-diagnose:", err)
		os.Exit(1)
	}
}
