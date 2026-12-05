//go:build !windows || !amd64

package processdiag

import "context"

func Attach(ctx context.Context, pid uint32, options Options) (*Session, error) {
	return nil, ErrUnsupported
}
