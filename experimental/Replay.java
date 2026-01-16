// Java version of replay.cc; entirely coded by Google Gemini
import java.io.FileInputStream;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.channels.FileChannel;

public class Replay {

    // --- Instruction Types ---
    private static final int TYPE_MALLOC = 0;
    private static final int TYPE_FREE = 1;
    private static final int TYPE_FREE_SIZED = 2;
    private static final int TYPE_MEMALIGN = 3;
    private static final int TYPE_REALLOC = 4;
    private static final int TYPE_SWITCH_THREAD = 5; // Ignored
    private static final int TYPE_KILL_THREAD = 6;   // Ignored
    private static final int TYPE_SET_TS_CPU = 7;    // Ignored

    private static final int MAX_REGISTERS = 1 << 24; // ~16 million
    private static final int INSTRUCTION_SIZE = 24;   // 8 byte header + 16 byte union

    // The "Register File"
    private static final byte[][] registers = new byte[MAX_REGISTERS][];

    public static void main(String[] args) throws IOException {
        if (args.length < 1) {
            System.err.println("Usage: java Replay <log_file>");
            System.exit(1);
        }

        long startTime = System.nanoTime();
        long totalInstructions = 0;
        long allocatedCount = 0;

        // Input buffer (1MB)
        ByteBuffer buffer = ByteBuffer.allocateDirect(1024 * 1024);
        buffer.order(ByteOrder.LITTLE_ENDIAN);

        try (FileInputStream fis = new FileInputStream(args[0]);
             FileChannel channel = fis.getChannel()) {

            while (channel.read(buffer) != -1) {
                buffer.flip();

                while (buffer.remaining() >= INSTRUCTION_SIZE) {
                    // 1. Header: [Type: 8 bits] [Reg: 56 bits]
                    long header = buffer.getLong();
                    int type = (int) (header & 0xFF);
                    int reg = (int) (header >>> 8);

                    // 2. Union parts
                    long union1 = buffer.getLong();
                    long union2 = buffer.getLong();

                    switch (type) {
                        case TYPE_MALLOC: {
                            long size = union1;
                            ensureNull(reg);
                            registers[reg] = new byte[safeIntCast(size)];
                            allocatedCount++;
                            break;
                        }

                        case TYPE_FREE: {
                            ensureNotNull(reg);
                            registers[reg] = null;
                            allocatedCount--;
                            break;
                        }

                        case TYPE_FREE_SIZED: {
                            ensureNotNull(reg);
                            registers[reg] = null;
                            allocatedCount--;
                            break;
                        }

                        case TYPE_MEMALIGN: {
                            long size = union1;
                            // union2 is align (ignored)
                            registers[reg] = new byte[safeIntCast(size)];
                            allocatedCount++;
                            break;
                        }

                        case TYPE_REALLOC: {
                            int oldReg = reg;
                            int newReg = safeIntCast(union1);
                            long newSize = union2;

                            ensureNotNull(oldReg);

                            // Safe realloc sequence:
                            // 1. Allocate new chunk first
                            byte[] newArray = new byte[safeIntCast(newSize)];

                            // 2. Free old (order is critical if oldReg == newReg)
                            registers[oldReg] = null;

                            // 3. Assign new
                            registers[newReg] = newArray;
                            break;
                        }

                        case TYPE_SWITCH_THREAD:
                        case TYPE_KILL_THREAD:
                        case TYPE_SET_TS_CPU:
                            // Metadata updates ignored
                            break;

                        default:
                            throw new IllegalStateException("Unknown instruction type: " + type);
                    }

                    totalInstructions++;

                    // Use power of 2 constant (4 << 20) to allow JIT optimization of modulo
                    if (totalInstructions % (4 << 20) == 0) {
                        printStatus(startTime, totalInstructions, allocatedCount);
                    }
                }

                buffer.compact();
            }
        }

        // Final report
        printStatus(startTime, totalInstructions, allocatedCount);
        System.out.println("\nFinished.");
    }

    private static void printStatus(long startTime, long totalInstructions, long allocatedCount) {
        long elapsedNanos = System.nanoTime() - startTime;
        double rate = (double) totalInstructions * 1e9 / elapsedNanos;

        Runtime rt = Runtime.getRuntime();
        long totalMB = rt.totalMemory() / (1024 * 1024);
        long freeMB = rt.freeMemory() / (1024 * 1024);

        System.out.printf("\rInstructions: %d | Rate: %.2f ops/sec | Allocated: %d | Total Mem: %d MB | Free Mem: %d MB",
                totalInstructions, rate, allocatedCount, totalMB, freeMB);
    }

    private static int safeIntCast(long value) {
        if (value < 0 || value > Integer.MAX_VALUE - 8) { // -8 safety margin for array headers
             throw new IllegalArgumentException("Allocation size too large or negative: " + value);
        }
        return (int) value;
    }

    private static void ensureNull(int reg) {
        if (registers[reg] != null) {
            throw new IllegalStateException("Register " + reg + " is not null (expected null)");
        }
    }

    private static void ensureNotNull(int reg) {
        if (registers[reg] == null) {
            throw new IllegalStateException("Register " + reg + " is null (expected allocated)");
        }
    }
}
