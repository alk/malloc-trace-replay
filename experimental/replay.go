// Go version of replay.cc; entirely produced by Google Gemini (mostly from Replay.java)
package main

import (
	"encoding/binary"
	"fmt"
	"io"
	"log"
	"os"
	"runtime"
	"time"
)

const (
	TypeMalloc       = 0
	TypeFree         = 1
	TypeFreeSized    = 2
	TypeMemalign     = 3
	TypeRealloc      = 4
	TypeSwitchThread = 5
	TypeKillThread   = 6
	TypeSetTsCpu     = 7

	MaxRegisters    = 1 << 24 // ~16 million
	InstructionSize = 24      // 8 byte header + 16 byte union
	BufferSize      = 1024 * 1024
)

// The "Register File"
var registers = make([][]byte, MaxRegisters)

func main() {
	if len(os.Args) < 2 {
		fmt.Fprintln(os.Stderr, "Usage: ./replay <log_file>")
		os.Exit(1)
	}

	f, err := os.Open(os.Args[1])
	if err != nil {
		log.Fatalf("Failed to open file: %v", err)
	}
	defer f.Close()

	startTime := time.Now()
	var totalInstructions int64
	var allocatedCount int64

	// Input buffer (1MB)
	buffer := make([]byte, BufferSize)
	offset := 0
	limit := 0

	for {
		// Read into the buffer starting from 'limit'
		n, err := f.Read(buffer[limit:])
		if n > 0 {
			limit += n
		}

		// Process as many instructions as possible
		for (limit - offset) >= InstructionSize {
			// 1. Header: [Type: 8 bits] [Reg: 56 bits]
			// We read 8 bytes (uint64)
			header := binary.LittleEndian.Uint64(buffer[offset : offset+8])
			typeCode := uint8(header & 0xFF)
			reg := int(header >> 8)

			// 2. Union parts
			union1 := binary.LittleEndian.Uint64(buffer[offset+8 : offset+16])
			union2 := binary.LittleEndian.Uint64(buffer[offset+16 : offset+24])

			offset += InstructionSize

			switch typeCode {
			case TypeMalloc:
				size := union1
				ensureNull(reg)
				registers[reg] = make([]byte, safeIntCast(size))
				allocatedCount++

			case TypeFree:
				ensureNotNull(reg)
				registers[reg] = nil
				allocatedCount--

			case TypeFreeSized:
				ensureNotNull(reg)
				registers[reg] = nil
				allocatedCount--

			case TypeMemalign:
				size := union1
				// union2 is align (ignored)
				registers[reg] = make([]byte, safeIntCast(size))
				allocatedCount++

			case TypeRealloc:
				oldReg := reg
				newReg := int(union1) // Java: safeIntCast(union1), but union1 is u64
				newSize := union2

				ensureNotNull(oldReg)

				// Safe realloc sequence:
				// 1. Allocate new chunk first
				newArray := make([]byte, safeIntCast(newSize))

				// 2. Free old (order is critical if oldReg == newReg)
				registers[oldReg] = nil

				// 3. Assign new
				registers[newReg] = newArray

			case TypeSwitchThread, TypeKillThread, TypeSetTsCpu:
				// Metadata updates ignored

			default:
				log.Fatalf("Unknown instruction type: %d", typeCode)
			}

			totalInstructions++

			if totalInstructions%(4<<20) == 0 {
				printStatus(startTime, totalInstructions, allocatedCount)
			}
		}

		// Compact buffer: move remaining bytes to the beginning
		if offset < limit {
			copy(buffer, buffer[offset:limit])
		}
		limit -= offset
		offset = 0

		if err == io.EOF {
			break
		}
		if err != nil {
			log.Fatalf("Error reading file: %v", err)
		}
	}

	// Final report
	printStatus(startTime, totalInstructions, allocatedCount)
	fmt.Println("\nFinished.")
}

func printStatus(startTime time.Time, totalInstructions, allocatedCount int64) {
	elapsed := time.Since(startTime)
	rate := float64(totalInstructions) * 1e9 / float64(elapsed.Nanoseconds())

	var m runtime.MemStats
	runtime.ReadMemStats(&m)

	totalMB := m.Sys / (1024 * 1024)
	allocMB := m.Alloc / (1024 * 1024)

	// Note: Go GC behaves differently than Java, so "Free Mem" isn't a direct 1:1 metric.
	// We display Sys (Total from OS) and Alloc (Currently used by objects).
	fmt.Printf("\rInstructions: %d | Rate: %.2f ops/sec | Allocated: %d | Total Sys: %d MB | Heap Alloc: %d MB",
		totalInstructions, rate, allocatedCount, totalMB, allocMB)
}

func safeIntCast(value uint64) int {
	res := int(value)
	// Check for overflow/truncation by casting back
	if uint64(res) != value {
		log.Fatalf("Allocation size too large for this system (int overflow): %d", value)
	}
	return res
}

func ensureNull(reg int) {
	if registers[reg] != nil {
		log.Fatalf("Register %d is not null (expected null)", reg)
	}
}

func ensureNotNull(reg int) {
	if registers[reg] == nil {
		log.Fatalf("Register %d is null (expected allocated)", reg)
	}
}
