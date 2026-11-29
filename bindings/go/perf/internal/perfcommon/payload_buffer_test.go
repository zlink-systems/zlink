package perfcommon

import (
	"bytes"
	"testing"
	"time"
)

func TestNewActiveMessageFromBufferCopiesStampedPayload(t *testing.T) {
	payload := bytes.Repeat([]byte{'a'}, 80)
	const sequence = 42
	message := NewActiveMessageFromBuffer(payload, sequence)
	defer message.Close()

	got := message.Data()
	if len(got) != len(payload) {
		t.Fatalf("message length = %d, want %d", len(got), len(payload))
	}
	header, ok := DecodeMetricHeader(got)
	if !ok || header.Phase != PhaseActive || header.Sequence != sequence || int(header.MsgSize) != len(payload) {
		t.Fatalf("message header = %+v, valid=%v", header, ok)
	}
	if !bytes.Equal(got[MetricHeaderSize:], payload[MetricHeaderSize:]) {
		t.Fatalf("message padding = %q, want prefilled bytes %q", got[MetricHeaderSize:], payload[MetricHeaderSize:])
	}
}

func TestNewWindowMessageFromBufferCopiesStampedPayload(t *testing.T) {
	payload := bytes.Repeat([]byte{'a'}, 80)
	message := NewWindowMessageFromBuffer(payload, time.Now().Add(-time.Second))
	defer message.Close()

	got := message.Data()
	if len(got) != len(payload) {
		t.Fatalf("message length = %d, want %d", len(got), len(payload))
	}
	header, ok := DecodeMetricHeader(got)
	if !ok || header.Phase != PhaseActive {
		t.Fatalf("message header = %+v, valid=%v", header, ok)
	}
	if !bytes.Equal(got[MetricHeaderSize:], payload[MetricHeaderSize:]) {
		t.Fatalf("message padding differs from prefilled payload")
	}
}

func TestNewActiveMessageFromBufferReturnsIndependentCopies(t *testing.T) {
	payload := bytes.Repeat([]byte{'a'}, 80)
	first := NewActiveMessageFromBuffer(payload, 1)
	defer first.Close()
	second := NewActiveMessageFromBuffer(payload, 2)
	defer second.Close()

	first.Data()[MetricHeaderSize] = 'x'
	if second.Data()[MetricHeaderSize] != 'a' {
		t.Fatal("messages share payload storage")
	}
	if payload[MetricHeaderSize] != 'a' {
		t.Fatal("message shares storage with reusable sender buffer")
	}
}
