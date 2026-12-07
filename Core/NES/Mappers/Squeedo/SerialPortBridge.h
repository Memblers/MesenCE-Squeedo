#pragma once
#include "pch.h"
#include "Shared/SerialPort.h"
#include "Utilities/SimpleLock.h"
#include "Shared/MessageManager.h"
#include "Utilities/HexUtilities.h"

class Pic18Peripherals;

// Bridges a host serial port to emulated serial peripherals.
// Shared as a global singleton — used by both the Squeedo mapper UART
// and the NesSerialAdapter controller device.
//
// Threading model:
//   - Emulation thread: calls SendByte() for TX, DrainRxBytes()/PollReceivedBytes() for RX
//   - Background thread: reads from serial port → RX queue,
//                        drains TX queue → writes to serial port
class SerialPortBridge
{
private:
	SerialPort _port;
	std::thread _thread;
	std::atomic<bool> _running = false;

	// TX queue: emulation thread → serial port
	deque<uint8_t> _txQueue;
	SimpleLock _txLock;

	// RX queue: serial port → PIC18 (Squeedo UART)
	deque<uint8_t> _rxQueue;
	SimpleLock _rxLock;
	// Set by the RX thread after enqueueing, checked (relaxed load) by the emu
	// thread's per-cycle poll so idle polling costs one load instead of a lock.
	std::atomic<bool> _rxPending = false;

	// Adapter RX queue: serial port → NesSerialAdapter (separate from PIC queue)
	deque<uint8_t> _adapterRxQueue;
	SimpleLock _adapterRxLock;

	// Error reporting (log once, not spammy)
	std::atomic<bool> _portError = false;

	// Diagnostic counters
	std::atomic<uint64_t> _txBytes { 0 };
	std::atomic<uint64_t> _rxBytes { 0 };
	std::chrono::steady_clock::time_point _lastStatusTime;

	// Port currently open (for reuse checks across ROM reloads)
	string _portName;
	uint32_t _baudRate = 0;

	void ThreadFunc()
	{
		uint8_t readBuf[256];
		uint8_t txBuf[256];

		while(_running.load(std::memory_order_relaxed)) {
			// Drain TX queue → write to serial port
			int txCount = 0;
			{
				LockHandler lock = _txLock.AcquireSafe();
				while(!_txQueue.empty() && txCount < (int)sizeof(txBuf)) {
					txBuf[txCount++] = _txQueue.front();
					_txQueue.pop_front();
				}
			}
			if(txCount > 0) {
				int written = _port.Write(txBuf, txCount);
				if(written < 0) {
					//Write failed or the port accepted nothing before the timeout -
					//the peer is wedged/disconnected. Stop the thread so Stop()'s join
					//can complete and the emulator is never wedged behind the port.
					_portError.store(true, std::memory_order_relaxed);
					break;
				}
				if(written < txCount) {
					//Partial write (timeout hit mid-chunk) - requeue the unsent
					//tail at the front so no bytes are lost
					LockHandler lock = _txLock.AcquireSafe();
					for(int i = txCount - 1; i >= written; i--) {
						_txQueue.push_front(txBuf[i]);
					}
				}
			}

			// Non-blocking read from serial port → RX queue
			int n = _port.Read(readBuf, sizeof(readBuf), 0);
			if(n > 0) {
				// Push to both RX queues (PIC and adapter)
				{
					LockHandler lock = _rxLock.AcquireSafe();
					for(int i = 0; i < n; i++) {
						_rxQueue.push_back(readBuf[i]);
					}
				}
				{
					LockHandler lock = _adapterRxLock.AcquireSafe();
					for(int i = 0; i < n; i++) {
						_adapterRxQueue.push_back(readBuf[i]);
					}
				}
				_rxPending.store(true, std::memory_order_release);
				_rxBytes.fetch_add(n, std::memory_order_relaxed);
			} else {
				// No data — yield briefly to avoid busy-spin
				std::this_thread::sleep_for(std::chrono::microseconds(100));
			}
		}

		//Thread is gone (clean Stop() or write error) - reflect it so IsRunning()
		//never reports a live bridge whose thread has already exited
		_running.store(false, std::memory_order_relaxed);
	}

public:
	SerialPortBridge() = default;
	~SerialPortBridge() { Stop(); }

	// Non-copyable
	SerialPortBridge(const SerialPortBridge&) = delete;
	SerialPortBridge& operator=(const SerialPortBridge&) = delete;

	// Global shared instance — prevents double-open when both Squeedo mapper
	// and NesControlManager want the same COM port.
	static inline SerialPortBridge* s_instance = nullptr;

	static SerialPortBridge* GetInstance() { return s_instance; }

	bool Start(const string& portName, uint32_t baudRate)
	{
		// If already open on the same port, just reuse
		if(s_instance && s_instance->IsRunning() && s_instance->GetPortName() == portName && s_instance->GetBaudRate() == baudRate) {
			MessageManager::Log("[SerialPortBridge] Already open, reusing existing connection");
			return true;
		}
		Stop();

		if(!_port.Open(portName, baudRate)) {
			MessageManager::Log("[SerialPortBridge] Failed to open serial port: " + portName);
			return false;
		}

		_running.store(true, std::memory_order_relaxed);
		_portError.store(false, std::memory_order_relaxed);
		_txBytes.store(0, std::memory_order_relaxed);
		_rxBytes.store(0, std::memory_order_relaxed);
		_lastStatusTime = std::chrono::steady_clock::now();
		_portName = portName;
		_baudRate = baudRate;
		_thread = std::thread(&SerialPortBridge::ThreadFunc, this);
		s_instance = this;

		MessageManager::Log("[SerialPortBridge] Serial port opened: " + portName + " @ " + std::to_string(baudRate));
		return true;
	}

	void Stop()
	{
		if(s_instance == this) s_instance = nullptr;
		_running.store(false, std::memory_order_relaxed);
		//Close the port BEFORE joining: if the bridge thread is blocked inside a
		//WriteFile/ReadFile on a wedged peer, closing the handle completes that I/O
		//with an error so the thread sees _running == false and exits. Without this,
		//a serial peer that stops draining hangs every ROM reload forever (the
		//reload path joins this thread in Squeedo::InitMapper).
		_port.Close();
		if(_thread.joinable()) {
			_thread.join();
		}

		// Drain queues
		{
			LockHandler lock = _txLock.AcquireSafe();
			_txQueue.clear();
		}
		{
			LockHandler lock = _rxLock.AcquireSafe();
			_rxQueue.clear();
		}
	}

	bool IsRunning() const { return _running.load(std::memory_order_relaxed) && _port.IsOpen(); }
	bool HasError() const { return _portError.load(std::memory_order_relaxed); }
	const string& GetPortName() const { return _portName; }
	uint32_t GetBaudRate() const { return _baudRate; }

	//Drop stale bytes (used when reusing the bridge across ROM reloads)
	void ClearQueues()
	{
		{
			LockHandler lock = _txLock.AcquireSafe();
			_txQueue.clear();
		}
		{
			LockHandler lock = _rxLock.AcquireSafe();
			_rxQueue.clear();
		}
		{
			LockHandler lock = _adapterRxLock.AcquireSafe();
			_adapterRxQueue.clear();
		}
	}

	// Called by emulation thread when PIC writes TXREG
	void SendByte(uint8_t byte)
	{
		if(!IsRunning()) return;
		LockHandler lock = _txLock.AcquireSafe();
		_txQueue.push_back(byte);
		_txBytes.fetch_add(1, std::memory_order_relaxed);

		// Log first 20 bytes sent
		uint64_t n = _txBytes.load(std::memory_order_relaxed);
		if(n <= 20) {
			MessageManager::Log("[Squeedo] TX byte #" + std::to_string(n) + ": 0x" + HexUtilities::ToHex(byte) + " ('" + (char)(byte >= 0x20 && byte < 0x7F ? byte : '.') + "')");
		}
	}

	// Called by emulation thread each NES cycle to drain RX queue into PIC
	// Returns number of bytes fed to the PIC
	int PollReceivedBytes(Pic18Peripherals* peripherals);

	// Drain received bytes from adapter queue (separate from PIC queue)
	int DrainRxBytes(uint8_t* buf, int maxLen)
	{
		int count = 0;
		LockHandler lock = _adapterRxLock.AcquireSafe();
		while(!_adapterRxQueue.empty() && count < maxLen) {
			buf[count++] = _adapterRxQueue.front();
			_adapterRxQueue.pop_front();
		}
		return count;
	}

	// Called by emulation thread to periodically log status
	void PollStatusLog()
	{
		auto now = std::chrono::steady_clock::now();
		if(std::chrono::duration_cast<std::chrono::seconds>(now - _lastStatusTime).count() >= 5) {
			_lastStatusTime = now;
			uint64_t tx = _txBytes.load(std::memory_order_relaxed);
			uint64_t rx = _rxBytes.load(std::memory_order_relaxed);
			bool err = _portError.load(std::memory_order_relaxed);
			MessageManager::Log("[Squeedo] Serial status: TX=" + std::to_string(tx) + " RX=" + std::to_string(rx) + (err ? " ERROR" : " OK"));
		}
	}
};