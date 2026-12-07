#pragma once
#include "pch.h"
#include "NES/Mappers/Squeedo/Pic18Types.h"
#include "Utilities/ISerializable.h"
#include "Utilities/Serializer.h"

class Pic18Cpu;
class NesConsole;
class Emulator;

// Indirect addressing modes through FSR0/1/2 (INDF/POSTINC/POSTDEC/PREINC/PLUSW).
enum class IndirectOp { Indf, PostInc, PostDec, PreInc, PlusW };

class Pic18Peripherals : public ISerializable
{
private:
	Pic18CpuState& _state;
	Pic18Cpu* _cpu = nullptr;
	NesConsole* _console = nullptr;
	Emulator* _emu = nullptr;  // non-owning; used to raise debug memory events

	// PSP (Parallel Slave Port) state
	uint8_t _pspLatchAddr = 0;    // Latched A0-A4 from NES address
	uint8_t _pspWriteData = 0;    // Data written by NES
	bool _pspReadStrobe = false;  // NES read active
	bool _pspWriteStrobe = false; // NES write active
        uint8_t _sfrRecursionDepth = 0; // FSR-indirect reentrancy guard

        // Timer0 state (16-bit)
        uint16_t _tmr0Prescaler = 0;
        uint16_t _tmr0PrescalerCounter = 0;

        // Timer1 state (16-bit)
        uint16_t _tmr1PrescalerCounter = 0;

        // Timer3 state (16-bit)
        uint16_t _tmr3PrescalerCounter = 0;

	// UART state
	bool _txBusy = false;
	uint8_t _txShiftReg = 0;
	int _txBitCount = 0;
	int _txCycleCounter = 0;
	// RX model = PIC18F4525 EUSART: a 2-deep FIFO (RCREG front + RSR behind it),
	// fed by UartRxTick at one byte per byte-time (pacing = shift-register timing).
	// _rxShiftReg is the RSR (-1 = empty); _rxInputQueue holds bytes the host
	// bridge delivered that have not finished "shifting in" yet.
	int _rxShiftReg = -1;
	int _rxBitCount = 0;
	int _rxCycleCounter = 0;  // byte-time pacing accumulator for UartRxTick
	uint32_t _uartBaudRate = 0;
	bool _rxDataReady = false;
	deque<uint8_t> _rxInputQueue;

	// Callbacks to mapper
	std::function<void(bool)> _irqCallback;
	std::function<void(uint8_t)> _txCallback;

	// Set by WriteSfr when PORTA/B/C or LATA/B/C are written,
	// so the mapper can skip ApplyGpioBanking when nothing changed.
	bool _gpioDirty = false;

	// Helper to get prescaler bits
	uint16_t GetTimer0PrescalerDiv();
	uint8_t GetTimer1PrescalerDiv();
	uint8_t GetTimer3PrescalerDiv();
	void IncrementTimer0(uint16_t ticks);
	uint16_t GetFSRAddr(int index);
	uint8_t GetTosIndex();

	// RMW cache: a read-modify-write instruction (e.g. INCF POSTINC2,F) touches the
	// same indirect register twice. The read resolves the target and applies the one
	// pointer update; the write-back reuses the cached target so the pointer updates
	// only once and both halves hit the same address. See AccessIndirect.
	bool _rmwCached = false;
	uint16_t _rmwSfr = 0;
	uint16_t _rmwTarget = 0;
	void UpdateFsr(int index, uint16_t value);
	uint16_t AccessIndirect(int index, uint16_t sfrAddr, IndirectOp op, bool isWrite);
	uint8_t ReadIndirect(int index, uint16_t sfrAddr, IndirectOp op, bool peek);
	void WriteIndirect(int index, uint16_t sfrAddr, IndirectOp op, uint8_t value, bool fromDebug);
	void WriteSfrInternal(uint16_t addr, uint8_t value, bool fromDebug);

public:
	Pic18Peripherals(Pic18CpuState& state, NesConsole* console);

	void SetCpu(Pic18Cpu* cpu) { _cpu = cpu; }
	void SetEmulator(Emulator* emu) { _emu = emu; }
	void SetIrqCallback(std::function<void(bool)> callback) { _irqCallback = callback; }
	void SetTxCallback(std::function<void(uint8_t)> callback) { _txCallback = callback; }

	// Called once per PIC instruction cycle
	void ClockTimers(int cycles);

	// One edge on the T0CKI pin (Timer0 external clock source). On the Squeedo
	// board the NES PPU's A12 line is wired to T0CKI, providing an MMC3-style
	// scanline counter (see Squeedo::NotifyVramAddressChange). Only counted when
	// TMR0ON=1, T0CS=1 (external clock) and the edge matches T0SE.
	void ClockTimer0External(bool risingEdge);

	// Returns true if PORTA/B/C were written since last check (clears the flag)
	bool CheckAndClearGpioDirty() { if(_gpioDirty) { _gpioDirty = false; return true; } return false; }

	// NES-side PSP interface
	uint8_t NesRead(uint8_t regAddr);
	void NesWrite(uint8_t regAddr, uint8_t value);

	// UART interface
	void SetUartBaudRate(uint32_t baud) { _uartBaudRate = baud; }
	void UartReceiveByte(uint8_t byte);
	void UartRxTick(int cycles);
	bool UartHasReceivedData() const { return _rxDataReady; }

	// SFR read/write (called by PIC18Cpu)
	// peek=true returns the same value a read would, but without side effects
	// (no FSR auto-inc/dec, no timer latches, no RCREG pop, no IBF clear)
	uint8_t ReadSfr(uint16_t addr, bool peek = false);
	// Returns false if the write was dropped (frozen address); fromDebug writes always apply.
	bool WriteSfr(uint16_t addr, uint8_t value, bool fromDebug = false);

	// Called at instruction boundaries (RAII in the CPU) so a RMW's cached indirect
	// target can't leak into the next instruction or an out-of-band access.
	void ResetRmwState() { _rmwCached = false; }

	// Assert/de-assert NES IRQ
	void SetNesIrq(bool active);

	void Serialize(Serializer& s) override;
};