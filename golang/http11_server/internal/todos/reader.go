package todos

import "bytes"

// bytesReader wraps a RawMessage as an io.Reader for json.Decoder.
func bytesReader(b []byte) *bytes.Reader { return bytes.NewReader(b) }
