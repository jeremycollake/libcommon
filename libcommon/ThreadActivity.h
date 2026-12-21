#pragma once

// ThreadActivity: which threads ran on each logical processor, and for how long, from context switch events (LatencyTest's
// Thread Activity tab, plans/core-execution-attribution.md in Process Lasso). This part has no ETW in it, so it can be tested
// with made-up event streams; LatencyTest::Monitor feeds it from its kernel session.
//
// Times are "elapsed ticks": QPC ticks of measuring time since the recording started (paused time left out), the same time
// line as LatencyTest's per-second history. Events of one processor arrive in order (ETW keeps a buffer per processor); the
// processors' streams interleave in any order.
//
// A thread's time on a processor runs from the context switch that put it there to the one that took it off, less the ISR
// and DPC time on that processor in between, which is counted on two rows of its own ("interrupts" and "DPCs") instead of
// being blamed on whichever thread they interrupted. The idle thread (thread 0) is not counted: time not listed was idle.
// Time before a processor's first context switch is unknown and not counted.
//
// Thread to process: from thread start and rundown events and a seed list (SystemProcessInformation); nothing opens a
// process or a thread.
//
// The ISR and DPC time is also kept per driver on each processor (QueryDrivers: what the two rows are made of). A driver
// is known by its load address, which stays the same while it is loaded; LatencyTest turns it into a name.

#include <windows.h>
#include <string>
#include <vector>
#include <deque>
#include <unordered_map>
#include <algorithm>

namespace ThreadActivity
{
	// process ids with a special meaning in a row's key
	constexpr DWORD SpecialProcessId = 0xFFFFFFFF;	// with RowIsr, RowDpc or RowOther as the thread id
	constexpr DWORD UnknownProcessId = 0xFFFFFFFE;	// a thread whose process is unknown
	enum RowKind : DWORD { RowThread = 0, RowIsr = 1, RowDpc = 2, RowOther = 3 };

	constexpr size_t SecondsKept = 61;			// per-second history: enough for "the last 60 seconds"
	constexpr size_t TopThreadsPerSecond = 32;	// a finished second keeps its busiest threads, the rest go to "other"
	constexpr size_t MaxKnownThreads = 262144;	// the thread to process map is rebuilt past this (thread churn)
	constexpr size_t MaxKnownProcesses = 16384;	// the process name map likewise
	// a processor's whole-recording totals keep at most this many threads: past it, the smaller half is added to "other"
	// (thread churn in a recording left open for hours)
	constexpr size_t MaxTotalsPerProcessor = 4096;
	// a processor's ISR and DPC drivers (in the whole recording, and in each second): past this many, a new driver's time
	// is added to the unknown driver's (drivers loaded and unloaded over and over)
	constexpr size_t MaxDriversPerProcessor = 1024;

	inline ULONGLONG MakeKey(const DWORD dwProcessId, const DWORD dwThreadId)
	{
		return (static_cast<ULONGLONG>(dwProcessId) << 32) | dwThreadId;
	}

	// a driver's key: its load address (page aligned, so bit 0 is free) with bit 0 set for its ISRs
	inline ULONGLONG MakeDriverKey(const ULONGLONG nModuleBase, const bool bIsr)
	{
		return (nModuleBase & ~1ULL) | (bIsr ? 1ULL : 0ULL);
	}

	struct Totals
	{
		ULONGLONG nTicks = 0;		// time on the processor, ISR/DPC time taken out
		ULONGLONG nSwitches = 0;	// times the thread was switched onto the processor
	};

	// one row of a query: a thread, or the ISR, DPC or "other threads" total
	struct Row
	{
		RowKind kind = RowThread;
		DWORD dwProcessId = 0;		// UnknownProcessId if not known
		DWORD dwThreadId = 0;
		std::wstring strProcess;	// empty if not known
		ULONGLONG nTicks = 0;
		ULONGLONG nSwitches = 0;
	};

	struct QueryResult
	{
		std::vector<Row> vRows;			// busiest first
		ULONGLONG nPeriodTicks = 0;		// the time the rows cover, per processor
		size_t nProcessors = 0;			// processors covered (the share of a row is nTicks / (nPeriodTicks * nProcessors))
	};

	struct DriverTotals
	{
		ULONGLONG nTicks = 0;		// exclusive ISR or DPC time
		ULONGLONG nCount = 0;		// ISRs or DPCs
		ULONGLONG nMaxTicks = 0;	// the longest one
	};

	// one driver's ISRs or DPCs in a QueryDrivers period
	struct DriverRow
	{
		ULONGLONG nModuleBase = 0;	// 0: no loaded driver (or past MaxDriversPerProcessor)
		DriverTotals totals;
	};

	//
	// the ImageFileName of a kernel Process event (Start, DCStart): UniqueProcessKey (pointer), ProcessId, ParentId,
	// SessionId, ExitStatus (4 bytes each), DirectoryTableBase (pointer), Flags (4 bytes, version 4 and later), UserSID
	// (null: 4 bytes; else a TOKEN_USER of two pointers, then the SID), ImageFileName (ANSI, NUL-terminated). False if the
	// data is too short or malformed.
	//
	inline bool ParseProcessEvent(const BYTE* pData, const size_t nLength, const size_t nPointer, const UCHAR nVersion,
		DWORD& dwProcessId, std::wstring& strImageName)
	{
		if (!pData || (4 != nPointer && 8 != nPointer) || nVersion < 3)
		{
			return false;
		}
		size_t nOffset = nPointer;	// UniqueProcessKey
		if (nLength < nOffset + 16)
		{
			return false;
		}
		memcpy(&dwProcessId, pData + nOffset, sizeof(dwProcessId));
		nOffset += 16 + nPointer;	// ProcessId, ParentId, SessionId, ExitStatus, DirectoryTableBase
		if (nVersion >= 4)
		{
			nOffset += 4;	// Flags
		}
		if (nLength < nOffset + 4)
		{
			return false;
		}
		ULONG nSidStart;
		memcpy(&nSidStart, pData + nOffset, sizeof(nSidStart));
		if (0 == nSidStart)
		{
			nOffset += 4;
		}
		else
		{
			const size_t nTokenUser = 2 * nPointer;
			// the SID: Revision, SubAuthorityCount, IdentifierAuthority (6 bytes), then 4 bytes per sub-authority
			if (nLength < nOffset + nTokenUser + 8)
			{
				return false;
			}
			const BYTE nSubAuthorities = pData[nOffset + nTokenUser + 1];
			if (nSubAuthorities > 15)
			{
				return false;
			}
			nOffset += nTokenUser + 8 + 4 * static_cast<size_t>(nSubAuthorities);
		}
		if (nLength <= nOffset)
		{
			return false;
		}
		const char* pszName = reinterpret_cast<const char*>(pData + nOffset);
		const size_t nNameLength = strnlen(pszName, nLength - nOffset);
		if (nNameLength == nLength - nOffset)
		{
			return false;	// not terminated inside the event
		}
		strImageName.clear();
		if (nNameLength)
		{
			const int nWide = MultiByteToWideChar(CP_ACP, 0, pszName, static_cast<int>(nNameLength), nullptr, 0);
			if (nWide > 0)
			{
				strImageName.resize(nWide);
				MultiByteToWideChar(CP_ACP, 0, pszName, static_cast<int>(nNameLength), &strImageName[0], nWide);
			}
		}
		return true;
	}

	//
	// the processes and threads that exist now, from NtQuerySystemInformation(SystemProcessInformation): no process or
	// thread is opened. vThreads: (process id, thread id); vProcesses: (process id, image name). Empty on failure.
	//
	inline void ReadSystemThreads(std::vector<std::pair<DWORD, DWORD>>& vThreads, std::vector<std::pair<DWORD, std::wstring>>& vProcesses)
	{
		struct UnicodeString_ { USHORT Length; USHORT MaximumLength; PWSTR Buffer; };
		struct ClientId_ { HANDLE UniqueProcess; HANDLE UniqueThread; };
		struct SystemThreadInformation_
		{
			LARGE_INTEGER KernelTime, UserTime, CreateTime;
			ULONG WaitTime;
			PVOID StartAddress;
			ClientId_ ClientId;
			LONG Priority;
			LONG BasePriority;
			ULONG ContextSwitches;
			ULONG ThreadState;
			ULONG WaitReason;
		};
		struct SystemProcessInformation_
		{
			ULONG NextEntryOffset;
			ULONG NumberOfThreads;
			LARGE_INTEGER WorkingSetPrivateSize;
			ULONG HardFaultCount;
			ULONG NumberOfThreadsHighWatermark;
			ULONGLONG CycleTime;
			LARGE_INTEGER CreateTime, UserTime, KernelTime;
			UnicodeString_ ImageName;
			LONG BasePriority;
			HANDLE UniqueProcessId;
			HANDLE InheritedFromUniqueProcessId;
			ULONG HandleCount;
			ULONG SessionId;
			ULONG_PTR UniqueProcessKey;
			SIZE_T PeakVirtualSize, VirtualSize;
			ULONG PageFaultCount;
			SIZE_T PeakWorkingSetSize, WorkingSetSize, QuotaPeakPagedPoolUsage, QuotaPagedPoolUsage, QuotaPeakNonPagedPoolUsage,
				QuotaNonPagedPoolUsage, PagefileUsage, PeakPagefileUsage, PrivatePageCount;
			LARGE_INTEGER ReadOperationCount, WriteOperationCount, OtherOperationCount, ReadTransferCount, WriteTransferCount, OtherTransferCount;
		};
		static_assert(sizeof(SystemProcessInformation_) == (sizeof(void*) == 8 ? 0x100 : 0xB8), "SYSTEM_PROCESS_INFORMATION layout");
		static_assert(sizeof(SystemThreadInformation_) == (sizeof(void*) == 8 ? 0x50 : 0x40), "SYSTEM_THREAD_INFORMATION layout");
		typedef LONG(NTAPI* NtQuerySystemInformation_t)(ULONG, PVOID, ULONG, PULONG);
		constexpr ULONG SystemProcessInformation = 5;
		constexpr LONG StatusInfoLengthMismatch = static_cast<LONG>(0xC0000004);

		vThreads.clear();
		vProcesses.clear();
		static const auto pNtQuerySystemInformation = reinterpret_cast<NtQuerySystemInformation_t>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation"));
		if (!pNtQuerySystemInformation)
		{
			return;
		}
		std::vector<BYTE> vBuffer(1024 * 1024);
		LONG status = StatusInfoLengthMismatch;
		for (int nTry = 0; nTry < 4 && StatusInfoLengthMismatch == status; nTry++)
		{
			ULONG nNeeded = 0;
			status = pNtQuerySystemInformation(SystemProcessInformation, vBuffer.data(), static_cast<ULONG>(vBuffer.size()), &nNeeded);
			if (StatusInfoLengthMismatch == status)
			{
				vBuffer.resize((std::max)(vBuffer.size() * 2, static_cast<size_t>(nNeeded) + 256 * 1024));
			}
		}
		if (status < 0)
		{
			return;
		}
		size_t nOffset = 0;
		for (;;)
		{
			if (nOffset + sizeof(SystemProcessInformation_) > vBuffer.size())
			{
				break;
			}
			const auto* pProcess = reinterpret_cast<const SystemProcessInformation_*>(vBuffer.data() + nOffset);
			const DWORD dwProcessId = static_cast<DWORD>(reinterpret_cast<ULONG_PTR>(pProcess->UniqueProcessId));
			if (pProcess->ImageName.Buffer && pProcess->ImageName.Length)
			{
				vProcesses.emplace_back(dwProcessId, std::wstring(pProcess->ImageName.Buffer, pProcess->ImageName.Length / sizeof(WCHAR)));
			}
			const size_t nThreadsEnd = nOffset + sizeof(SystemProcessInformation_) + static_cast<size_t>(pProcess->NumberOfThreads) * sizeof(SystemThreadInformation_);
			if (nThreadsEnd <= vBuffer.size())
			{
				const auto* pThreads = reinterpret_cast<const SystemThreadInformation_*>(pProcess + 1);
				for (ULONG n = 0; n < pProcess->NumberOfThreads; n++)
				{
					vThreads.emplace_back(dwProcessId, static_cast<DWORD>(reinterpret_cast<ULONG_PTR>(pThreads[n].ClientId.UniqueThread)));
				}
			}
			if (!pProcess->NextEntryOffset)
			{
				break;
			}
			nOffset += pProcess->NextEntryOffset;
		}
	}

	//
	// the tracker. Not thread safe: the caller serializes (LatencyTest::Monitor holds its lock).
	//
	class Tracker
	{
	public:
		void SetFrequency(const ULONGLONG nFrequency)
		{
			m_nFrequency = nFrequency ? nFrequency : 1;
		}

		bool IsEnabled() const
		{
			return m_bEnabled;
		}

		// the newest event seen (elapsed ticks)
		ULONGLONG GetLatest() const
		{
			return m_nLatest;
		}

		// recording starts (or resumes) at nElapsed; processors are unknown until their first context switch
		void Enable(const ULONGLONG nElapsed)
		{
			if (!m_bEnabled)
			{
				m_bEnabled = true;
				if (!m_bStarted)
				{
					m_bStarted = true;
					m_nStart = nElapsed;
				}
				m_nLatest = (std::max)(m_nLatest, nElapsed);
			}
		}

		// recording stops at nElapsed: the slices still running are counted up to then
		void Disable(const ULONGLONG nElapsed)
		{
			if (!m_bEnabled)
			{
				return;
			}
			for (size_t n = 0; n < m_vProcessors.size(); n++)
			{
				Processor& cpu = m_vProcessors[n];
				if (cpu.bKnown)
				{
					if (cpu.dwThreadId && nElapsed > cpu.nSliceStart)
					{
						Credit(cpu, MakeKey(cpu.dwProcessId, cpu.dwThreadId), cpu.nSliceStart, nElapsed, cpu.nSliceInterrupts);
					}
					cpu.bKnown = false;
				}
			}
			m_nLatest = (std::max)(m_nLatest, nElapsed);
			m_bEnabled = false;
		}

		// clears the results (the thread and process names are kept); a recording that is on goes on from nElapsed
		void Clear(const ULONGLONG nElapsed)
		{
			m_vProcessors.clear();
			m_bStarted = m_bEnabled;
			m_nStart = nElapsed;
			m_nLatest = nElapsed;
		}

		// thread start or rundown: which process a thread belongs to
		void OnThread(const DWORD dwProcessId, const DWORD dwThreadId)
		{
			if (m_mapThreads.size() >= MaxKnownThreads && !m_mapThreads.count(dwThreadId))
			{
				m_mapThreads.clear();
			}
			m_mapThreads[dwThreadId] = dwProcessId;
		}

		void OnProcess(const DWORD dwProcessId, const std::wstring& strName)
		{
			if (!strName.empty())
			{
				if (m_mapProcesses.size() >= MaxKnownProcesses && !m_mapProcesses.count(dwProcessId))
				{
					m_mapProcesses.clear();
				}
				m_mapProcesses[dwProcessId] = strName;
			}
		}

		bool IsThreadKnown(const DWORD dwThreadId) const
		{
			return 0 == dwThreadId || m_mapThreads.count(dwThreadId) > 0;
		}

		// a context switch on nProcessor at nElapsed: dwNewThreadId runs from now on
		void OnSwitch(const USHORT nProcessor, const ULONGLONG nElapsed, const DWORD dwNewThreadId)
		{
			if (!m_bEnabled)
			{
				return;
			}
			Processor& cpu = GetProcessor(nProcessor);
			if (cpu.bKnown && cpu.dwThreadId && nElapsed > cpu.nSliceStart)
			{
				Credit(cpu, MakeKey(cpu.dwProcessId, cpu.dwThreadId), cpu.nSliceStart, nElapsed, cpu.nSliceInterrupts);
			}
			cpu.bKnown = true;
			cpu.dwThreadId = dwNewThreadId;
			cpu.dwProcessId = dwNewThreadId ? LookUpProcess(dwNewThreadId) : 0;
			cpu.nSliceStart = nElapsed;
			cpu.nSliceInterrupts = 0;
			if (dwNewThreadId)
			{
				const ULONGLONG nKey = MakeKey(cpu.dwProcessId, dwNewThreadId);
				if (cpu.mapTotals.size() >= MaxTotalsPerProcessor + 3 && !cpu.mapTotals.count(nKey))
				{
					FoldTotals(cpu);
				}
				cpu.mapTotals[nKey].nSwitches++;
				if (Second* pSecond = GetSecond(cpu, nElapsed))
				{
					pSecond->map[nKey].nSwitches++;
				}
			}
			m_nLatest = (std::max)(m_nLatest, nElapsed);
		}

		// an ISR or DPC of the driver loaded at nModuleBase (0: unknown) that ended on nProcessor at nElapsed and ran for
		// nTicks (its exclusive time)
		void OnInterrupt(const USHORT nProcessor, const ULONGLONG nElapsed, const ULONGLONG nTicks, const bool bIsr, const ULONGLONG nModuleBase = 0)
		{
			if (!m_bEnabled)
			{
				return;
			}
			Processor& cpu = GetProcessor(nProcessor);
			const ULONGLONG nKey = MakeKey(SpecialProcessId, bIsr ? RowIsr : RowDpc);
			Totals& totals = cpu.mapTotals[nKey];
			totals.nTicks += nTicks;
			totals.nSwitches++;
			const ULONGLONG nDriverKey = MakeDriverKey(nModuleBase, bIsr);
			AddDriver(cpu.mapDrivers, nDriverKey, nTicks);
			if (Second* pSecond = GetSecond(cpu, nElapsed))
			{
				Totals& second = pSecond->map[nKey];
				second.nTicks += nTicks;
				second.nSwitches++;
				AddDriver(pSecond->mapDrivers, nDriverKey, nTicks);
			}
			if (cpu.bKnown)
			{
				cpu.nSliceInterrupts += nTicks;
			}
			m_nLatest = (std::max)(m_nLatest, nElapsed);
		}

		// the rows for one processor (or every processor with nProcessor < 0) over the last nSeconds of the recording (0:
		// the whole recording), busiest first, at most nMaxRows threads (the rest are added up as RowOther). The slices
		// still running count up to the newest event.
		QueryResult Query(const int nProcessor, const unsigned nSeconds, const size_t nMaxRows) const
		{
			QueryResult result;
			if (!m_bStarted)
			{
				return result;
			}
			const ULONGLONG nEnd = m_nLatest;
			ULONGLONG nFrom = 0, nFirstSecond = 0;
			GetPeriod(nSeconds, nFrom, nFirstSecond);
			result.nPeriodTicks = nEnd > nFrom ? nEnd - nFrom : 0;

			std::unordered_map<ULONGLONG, Totals> mapSum;
			auto add = [&](const std::unordered_map<ULONGLONG, Totals>& map)
				{
					for (const auto& entry : map)
					{
						Totals& sum = mapSum[entry.first];
						sum.nTicks += entry.second.nTicks;
						sum.nSwitches += entry.second.nSwitches;
					}
				};
			const DWORD dwProcessors = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
			result.nProcessors = nProcessor >= 0 ? 1 : (std::max)(static_cast<size_t>(dwProcessors), m_vProcessors.size());
			for (size_t n = 0; n < m_vProcessors.size(); n++)
			{
				if (nProcessor >= 0 && n != static_cast<size_t>(nProcessor))
				{
					continue;
				}
				const Processor& cpu = m_vProcessors[n];
				if (!nSeconds)
				{
					add(cpu.mapTotals);
				}
				else
				{
					for (size_t nIndex = 0; nIndex < cpu.dqSeconds.size(); nIndex++)
					{
						if (cpu.nFirstSecond + nIndex >= nFirstSecond)
						{
							add(cpu.dqSeconds[nIndex].map);
						}
					}
				}
				// the slice still running
				if (m_bEnabled && cpu.bKnown && cpu.dwThreadId && nEnd > cpu.nSliceStart)
				{
					const ULONGLONG nStart = (std::max)(cpu.nSliceStart, nFrom);
					if (nEnd > nStart)
					{
						const ULONGLONG nRunning = nEnd - nStart;
						mapSum[MakeKey(cpu.dwProcessId, cpu.dwThreadId)].nTicks += nRunning > cpu.nSliceInterrupts ? nRunning - cpu.nSliceInterrupts : 0;
					}
				}
			}

			std::vector<std::pair<ULONGLONG, Totals>> vSorted(mapSum.begin(), mapSum.end());
			std::sort(vSorted.begin(), vSorted.end(), [](const std::pair<ULONGLONG, Totals>& a, const std::pair<ULONGLONG, Totals>& b)
				{
					return a.second.nTicks != b.second.nTicks ? a.second.nTicks > b.second.nTicks : a.first < b.first;
				});
			Row other;
			other.kind = RowOther;
			other.dwProcessId = SpecialProcessId;
			size_t nThreads = 0;
			for (const auto& entry : vSorted)
			{
				const DWORD dwProcessId = static_cast<DWORD>(entry.first >> 32);
				const DWORD dwThreadId = static_cast<DWORD>(entry.first);
				if (!entry.second.nTicks && !entry.second.nSwitches)
				{
					continue;
				}
				if (SpecialProcessId == dwProcessId && RowOther == dwThreadId)
				{
					other.nTicks += entry.second.nTicks;
					other.nSwitches += entry.second.nSwitches;
					continue;
				}
				if (SpecialProcessId != dwProcessId && nThreads >= nMaxRows)
				{
					other.nTicks += entry.second.nTicks;
					other.nSwitches += entry.second.nSwitches;
					continue;
				}
				Row row;
				row.dwProcessId = dwProcessId;
				row.dwThreadId = dwThreadId;
				row.nTicks = entry.second.nTicks;
				row.nSwitches = entry.second.nSwitches;
				if (SpecialProcessId == dwProcessId)
				{
					row.kind = static_cast<RowKind>(dwThreadId);
				}
				else
				{
					nThreads++;
					const auto it = m_mapProcesses.find(dwProcessId);
					if (it != m_mapProcesses.end())
					{
						row.strProcess = it->second;
					}
					else if (4 == dwProcessId)
					{
						row.strProcess = L"System";
					}
				}
				result.vRows.push_back(std::move(row));
			}
			if (other.nTicks || other.nSwitches)
			{
				result.vRows.push_back(std::move(other));
			}
			return result;
		}

		// the drivers whose ISRs (bIsr) or DPCs ran on one processor (or every processor with nProcessor < 0) over the
		// same period as Query, busiest first: what Query's ISR or DPC row is made of
		std::vector<DriverRow> QueryDrivers(const int nProcessor, const unsigned nSeconds, const bool bIsr) const
		{
			std::vector<DriverRow> vRows;
			if (!m_bStarted)
			{
				return vRows;
			}
			ULONGLONG nFrom = 0, nFirstSecond = 0;
			GetPeriod(nSeconds, nFrom, nFirstSecond);
			std::unordered_map<ULONGLONG, DriverTotals> mapSum;
			auto add = [&](const std::unordered_map<ULONGLONG, DriverTotals>& map)
				{
					for (const auto& entry : map)
					{
						if ((0 != (entry.first & 1)) == bIsr)
						{
							DriverTotals& sum = mapSum[entry.first];
							sum.nTicks += entry.second.nTicks;
							sum.nCount += entry.second.nCount;
							sum.nMaxTicks = (std::max)(sum.nMaxTicks, entry.second.nMaxTicks);
						}
					}
				};
			for (size_t n = 0; n < m_vProcessors.size(); n++)
			{
				if (nProcessor >= 0 && n != static_cast<size_t>(nProcessor))
				{
					continue;
				}
				const Processor& cpu = m_vProcessors[n];
				if (!nSeconds)
				{
					add(cpu.mapDrivers);
				}
				else
				{
					for (size_t nIndex = 0; nIndex < cpu.dqSeconds.size(); nIndex++)
					{
						if (cpu.nFirstSecond + nIndex >= nFirstSecond)
						{
							add(cpu.dqSeconds[nIndex].mapDrivers);
						}
					}
				}
			}
			for (const auto& entry : mapSum)
			{
				DriverRow row;
				row.nModuleBase = entry.first & ~1ULL;
				row.totals = entry.second;
				vRows.push_back(row);
			}
			std::sort(vRows.begin(), vRows.end(), [](const DriverRow& a, const DriverRow& b)
				{
					return a.totals.nTicks != b.totals.nTicks ? a.totals.nTicks > b.totals.nTicks : a.nModuleBase < b.nModuleBase;
				});
			return vRows;
		}

	private:
		struct Second
		{
			std::unordered_map<ULONGLONG, Totals> map;
			std::unordered_map<ULONGLONG, DriverTotals> mapDrivers;	// by MakeDriverKey
		};

		// the start of the last nSeconds of the recording (0: all of it), and the first history second in it. The history
		// is kept in whole seconds, so a period starts at the beginning of a second.
		void GetPeriod(const unsigned nSeconds, ULONGLONG& nFrom, ULONGLONG& nFirstSecond) const
		{
			const ULONGLONG nEnd = m_nLatest;
			nFrom = m_nStart;
			nFirstSecond = 0;
			if (nSeconds && nEnd > static_cast<ULONGLONG>(nSeconds) * m_nFrequency)
			{
				nFirstSecond = (nEnd - static_cast<ULONGLONG>(nSeconds) * m_nFrequency) / m_nFrequency;
				nFrom = (std::max)(nFrom, nFirstSecond * m_nFrequency);
			}
		}

		static void AddDriver(std::unordered_map<ULONGLONG, DriverTotals>& map, ULONGLONG nDriverKey, const ULONGLONG nTicks)
		{
			if (map.size() >= MaxDriversPerProcessor && !map.count(nDriverKey))
			{
				nDriverKey &= 1;	// the unknown driver's key, ISR or DPC
			}
			DriverTotals& totals = map[nDriverKey];
			totals.nTicks += nTicks;
			totals.nCount++;
			totals.nMaxTicks = (std::max)(totals.nMaxTicks, nTicks);
		}

		struct Processor
		{
			bool bKnown = false;			// a context switch has been seen since the recording (re)started
			DWORD dwThreadId = 0;			// running now (0: idle)
			DWORD dwProcessId = 0;
			ULONGLONG nSliceStart = 0;		// when it was switched in
			ULONGLONG nSliceInterrupts = 0;	// ISR/DPC time on this processor since then
			std::unordered_map<ULONGLONG, Totals> mapTotals;	// the whole recording
			std::unordered_map<ULONGLONG, DriverTotals> mapDrivers;	// the whole recording's ISR/DPC time by MakeDriverKey
			std::deque<Second> dqSeconds;	// the last SecondsKept seconds, oldest first
			ULONGLONG nFirstSecond = 0;		// the second of dqSeconds.front()
		};

		Processor& GetProcessor(const USHORT nProcessor)
		{
			if (nProcessor >= m_vProcessors.size())
			{
				m_vProcessors.resize(static_cast<size_t>(nProcessor) + 1);
			}
			return m_vProcessors[nProcessor];
		}

		DWORD LookUpProcess(const DWORD dwThreadId) const
		{
			const auto it = m_mapThreads.find(dwThreadId);
			return it != m_mapThreads.end() ? it->second : UnknownProcessId;
		}

		// the whole-recording totals past MaxTotalsPerProcessor threads: the busier half stays, the rest is added to
		// "other". The thread running now stays (its slice is credited to it later).
		static void FoldTotals(Processor& cpu)
		{
			std::vector<std::pair<ULONGLONG, Totals>> vThreads;
			std::unordered_map<ULONGLONG, Totals> mapKept;
			const ULONGLONG nRunning = cpu.dwThreadId ? MakeKey(cpu.dwProcessId, cpu.dwThreadId) : 0;
			for (const auto& entry : cpu.mapTotals)
			{
				if (SpecialProcessId == static_cast<DWORD>(entry.first >> 32) || (nRunning && entry.first == nRunning))
				{
					mapKept.insert(entry);
				}
				else
				{
					vThreads.push_back(entry);
				}
			}
			std::sort(vThreads.begin(), vThreads.end(), [](const std::pair<ULONGLONG, Totals>& a, const std::pair<ULONGLONG, Totals>& b)
				{
					return a.second.nTicks != b.second.nTicks ? a.second.nTicks > b.second.nTicks : a.first < b.first;
				});
			Totals& other = mapKept[MakeKey(SpecialProcessId, RowOther)];
			for (size_t n = 0; n < vThreads.size(); n++)
			{
				if (n < MaxTotalsPerProcessor / 2)
				{
					mapKept.insert(vThreads[n]);
				}
				else
				{
					other.nTicks += vThreads[n].second.nTicks;
					other.nSwitches += vThreads[n].second.nSwitches;
				}
			}
			cpu.mapTotals.swap(mapKept);
		}

		// a finished second keeps its TopThreadsPerSecond busiest threads, and the ISR/DPC rows; the rest become "other"
		static void Compress(Second& second)
		{
			size_t nThreads = 0;
			for (const auto& entry : second.map)
			{
				if (SpecialProcessId != static_cast<DWORD>(entry.first >> 32))
				{
					nThreads++;
				}
			}
			if (nThreads <= TopThreadsPerSecond)
			{
				return;
			}
			std::vector<std::pair<ULONGLONG, Totals>> vThreads;
			std::unordered_map<ULONGLONG, Totals> mapKept;
			for (const auto& entry : second.map)
			{
				if (SpecialProcessId == static_cast<DWORD>(entry.first >> 32))
				{
					mapKept.insert(entry);
				}
				else
				{
					vThreads.push_back(entry);
				}
			}
			std::sort(vThreads.begin(), vThreads.end(), [](const std::pair<ULONGLONG, Totals>& a, const std::pair<ULONGLONG, Totals>& b)
				{
					return a.second.nTicks > b.second.nTicks;
				});
			Totals& other = mapKept[MakeKey(SpecialProcessId, RowOther)];
			for (size_t n = 0; n < vThreads.size(); n++)
			{
				if (n < TopThreadsPerSecond)
				{
					mapKept.insert(vThreads[n]);
				}
				else
				{
					other.nTicks += vThreads[n].second.nTicks;
					other.nSwitches += vThreads[n].second.nSwitches;
				}
			}
			second.map.swap(mapKept);
		}

		// the history second of a time on this processor, or null if it is older than the history kept
		Second* GetSecond(Processor& cpu, const ULONGLONG nElapsed)
		{
			const ULONGLONG nSecond = nElapsed / m_nFrequency;
			if (cpu.dqSeconds.empty())
			{
				cpu.nFirstSecond = nSecond;
			}
			if (nSecond < cpu.nFirstSecond)
			{
				return nullptr;
			}
			if (nSecond >= cpu.nFirstSecond + cpu.dqSeconds.size() + SecondsKept)
			{
				// a long gap (paused): start the history over at this second
				cpu.dqSeconds.clear();
				cpu.nFirstSecond = nSecond;
			}
			while (cpu.nFirstSecond + cpu.dqSeconds.size() <= nSecond)
			{
				if (!cpu.dqSeconds.empty())
				{
					Compress(cpu.dqSeconds.back());
				}
				cpu.dqSeconds.emplace_back();
				if (cpu.dqSeconds.size() > SecondsKept)
				{
					cpu.dqSeconds.pop_front();
					cpu.nFirstSecond++;
				}
			}
			return &cpu.dqSeconds[static_cast<size_t>(nSecond - cpu.nFirstSecond)];
		}

		// a slice from nStart to nEnd, less nInterrupts of ISR/DPC time, spread over the seconds it covers
		void Credit(Processor& cpu, const ULONGLONG nKey, const ULONGLONG nStart, const ULONGLONG nEnd, const ULONGLONG nInterrupts)
		{
			const ULONGLONG nDuration = nEnd - nStart;
			const ULONGLONG nNet = nDuration > nInterrupts ? nDuration - nInterrupts : 0;
			cpu.mapTotals[nKey].nTicks += nNet;
			if (!nNet)
			{
				return;
			}
			ULONGLONG nCredited = 0;
			for (ULONGLONG nAt = nStart; nAt < nEnd;)
			{
				const ULONGLONG nSecondEnd = (nAt / m_nFrequency + 1) * m_nFrequency;
				const ULONGLONG nPieceEnd = (std::min)(nEnd, nSecondEnd);
				// the last piece takes the rounding remainder
				const ULONGLONG nPiece = nPieceEnd == nEnd ? nNet - nCredited
					: static_cast<ULONGLONG>(static_cast<double>(nNet) * static_cast<double>(nPieceEnd - nAt) / static_cast<double>(nDuration));
				nCredited += nPiece;
				if (Second* pSecond = GetSecond(cpu, nAt))
				{
					pSecond->map[nKey].nTicks += nPiece;
				}
				nAt = nPieceEnd;
			}
		}

		ULONGLONG m_nFrequency = 1;
		bool m_bEnabled = false;
		bool m_bStarted = false;		// enabled at least once since the last Clear
		ULONGLONG m_nStart = 0;			// when the results start
		ULONGLONG m_nLatest = 0;		// the newest event seen
		std::vector<Processor> m_vProcessors;
		std::unordered_map<DWORD, DWORD> m_mapThreads;			// thread id to process id
		std::unordered_map<DWORD, std::wstring> m_mapProcesses;	// process id to image name
	};
}
