package core

import (
	"strings"
	"testing"
	"time"

	"golang.org/x/sys/unix"
)

// pair returns a connected socketpair [readEnd writerEnd] with a recv
// timeout on the read end so a missing response fails fast.
func pair(t *testing.T) [2]int {
	t.Helper()
	fds, err := unix.Socketpair(unix.AF_UNIX, unix.SOCK_STREAM, 0)
	if err != nil {
		t.Fatalf("Socketpair: %v", err)
	}
	tv := timeoutVal(5 * time.Second)
	_ = unix.SetsockoptTimeval(fds[0], unix.SOL_SOCKET, unix.SO_RCVTIMEO, &tv)
	t.Cleanup(func() {
		_ = unix.Close(fds[0])
		_ = unix.Close(fds[1])
	})
	return fds
}

// closeFD closes fd (double-close tolerated for test cleanup paths).
func closeFD(t *testing.T, fd int) {
	t.Helper()
	_ = unix.Close(fd)
}

// readAvailable drains whatever is available on fd until a short
// timeout/EOF, returning the accumulated bytes. Used to capture one
// complete response written by SendResponse/ServeStaticFile.
func readAvailable(t *testing.T, fd int) string {
	t.Helper()
	tv := timeoutVal(300 * time.Millisecond)
	_ = unix.SetsockoptTimeval(fd, unix.SOL_SOCKET, unix.SO_RCVTIMEO, &tv)
	var sb strings.Builder
	buf := make([]byte, 8192)
	for {
		n, err := unix.Read(fd, buf)
		if n > 0 {
			sb.Write(buf[:n])
			continue
		}
		if err != nil {
			break
		}
		break // EOF
	}
	return sb.String()
}
