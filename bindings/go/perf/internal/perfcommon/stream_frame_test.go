// SPDX-License-Identifier: MPL-2.0

package perfcommon

import (
	"bytes"
	"encoding/binary"
	"testing"
)

func TestStreamFrameRetainsCompletePacket(t *testing.T) {
	header := NewMessage([]byte{0x12, 0x34})
	body := NewMessage(bytes.Repeat([]byte{0x56, 0x78}, 32768))
	defer header.Close()
	defer body.Close()
	framed := FrameStreamPacketMessage(header, body)
	defer framed.Close()
	data := framed.Data()
	if binary.BigEndian.Uint16(data[:2]) != 2 || binary.BigEndian.Uint32(data[2:6]) != 65536 ||
		!bytes.Equal(data[6:8], header.Data()) || !bytes.Equal(data[8:], body.Data()) {
		t.Fatal("echo framing or payload differs")
	}
}

func BenchmarkStreamFrame64KiB(b *testing.B) {
	header := NewMessage([]byte{0x12, 0x34})
	body := NewMessage(make([]byte, 65536))
	defer header.Close()
	defer body.Close()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		framed := FrameStreamPacketMessage(header, body)
		_ = framed.Close()
	}
}
