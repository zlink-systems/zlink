package systems.zlink.perf.multi;

import org.junit.jupiter.api.Test;
import systems.zlink.contracts.messaging.Message;
import systems.zlink.perf.PerfUtil;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertNotSame;

class PerfPayloadCopyContractTest {
    private static final int MESSAGE_SIZE = 64;
    private static final byte PHASE = (byte) PerfUtil.PHASE_ACTIVE;

    @Test
    void preparedBufferIsStampedAndCopiedAsFreshFullFrames() {
        byte[] prepared = PerfUtil.preparePayloadBuffer(MESSAGE_SIZE);
        byte padding = prepared[PerfUtil.HEADER_SIZE];
        try (Message first = PerfUtil.payload(prepared, MESSAGE_SIZE, PHASE,
                 0x1020304050607080L, 0x1122334455667788L);
             Message second = PerfUtil.payload(prepared, MESSAGE_SIZE, PHASE,
                 0x0102030405060708L, 0x8877665544332211L)) {
            assertNotSame(first, second, "each send must get a new Message");
            assertEquals(MESSAGE_SIZE, first.size());
            assertEquals(MESSAGE_SIZE, second.size());
            assertHeader(first, 0x1020304050607080L, 0x1122334455667788L);
            assertHeader(second, 0x0102030405060708L, 0x8877665544332211L);
            for (int index = PerfUtil.HEADER_SIZE; index < MESSAGE_SIZE;
                 index++) {
                assertEquals(padding, first.readByte(index));
                assertEquals(padding, second.readByte(index));
            }

            first.writeByte(PerfUtil.HEADER_SIZE, (byte) (padding ^ 0x7f));
            assertEquals(padding, prepared[PerfUtil.HEADER_SIZE]);
            assertEquals(padding, second.readByte(PerfUtil.HEADER_SIZE));
        }
    }

    @Test
    void eachCopyIsIndependentFromBufferAndOtherMessages() {
        byte[] prepared = PerfUtil.preparePayloadBuffer(MESSAGE_SIZE);
        byte padding = prepared[PerfUtil.HEADER_SIZE];
        try (Message first = PerfUtil.payload(prepared, MESSAGE_SIZE, PHASE,
                 31L, 41L);
             Message second = PerfUtil.payload(prepared, MESSAGE_SIZE, PHASE,
                 32L, 42L)) {
            first.writeByte(PerfUtil.HEADER_SIZE, (byte) (padding ^ 0x7f));
            assertEquals(padding, prepared[PerfUtil.HEADER_SIZE]);
            assertEquals(padding, second.readByte(PerfUtil.HEADER_SIZE));
        }
    }

    private static void assertHeader(Message frame, long sequence,
                                     long timestamp) {
        assertEquals(0x5A4C4E4B, frame.readIntLe(0));
        assertEquals(PerfUtil.runId(), frame.readIntLe(4));
        assertEquals(PHASE, frame.readByte(8));
        assertEquals(MESSAGE_SIZE, frame.readIntLe(9));
        assertEquals(sequence, frame.readLongLe(13));
        assertEquals(timestamp, frame.readLongLe(21));
    }
}
