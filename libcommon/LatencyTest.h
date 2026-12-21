#pragma once

// LatencyTest: ISR and DPC execution times per driver and per CPU, timer wake latency and (optionally) hard page faults
// per process, from a real-time kernel ETW session (plans/dpc-latency-monitor.md in Process Lasso). No kernel driver.
//
// Session: Windows 8+ starts a private system logger (EVENT_TRACE_SYSTEM_LOGGER_MODE) named SessionName, so it never
// collides with WPR, xperf or other tools that use "NT Kernel Logger". Windows 7 has to use "NT Kernel Logger"; a
// volatile registry marker records that we own it, so a session left by a crashed Process Lasso can be stopped while
// one owned by another tool is left alone.
//
// Execution time = event timestamp - InitialTime (both raw QPC: ClientContext 1 plus PROCESS_TRACE_MODE_RAW_TIMESTAMP),
// less the time of ISRs/DPCs nested in it on the same CPU (NestedExecutions), so it matches xperf -a dpcisr.
// Routine addresses map to kernel modules from SystemModuleInformation. Framework drivers (Wdf01000.sys, ndis.sys,
// storport.sys, dxgkrnl.sys, ...) run callbacks for many client drivers, so their entries cover several drivers.
//
// Thread wake latency: a time-critical thread waits on a 1 ms timer; for each wake, the latency is the time from the
// kernel readying the thread (its ReadyThread event) to the thread running (QPC right after the wait returns). That leaves
// out timer granularity, which a due-time comparison would measure instead, and needs no change to the system timer.
//
// Thread activity (optional, Start's bThreadActivity): context switch, process and thread events feed ThreadActivity's
// tracker, which counts each thread's time on each processor (ISR/DPC time on their own rows, and per driver). Names come from the
// events and a SystemProcessInformation list; no process or thread is opened for them.
//
// Nothing runs until Start(); Stop() ends the session and threads and keeps the results, so Start() resumes.

#include <windows.h>
// Process Lasso's NtApi.h includes the DDK ntddk.h (inside namespace NT), which leaves _NTDDK_ defined, and with it
// evntrace.h declares only its kernel-mode subset (no sessions, no consumers)
#pragma push_macro("_NTDDK_")
#undef _NTDDK_
#include <evntrace.h>
#include <evntcons.h>
#pragma pop_macro("_NTDDK_")
#include <string>
#include <vector>
#include <map>
#include <unordered_map>
#include <deque>
#include <set>
#include <algorithm>
#include <cwctype>
#include "ThreadActivity.h"

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "version.lib")

#ifndef EVENT_TRACE_SYSTEM_LOGGER_MODE
#define EVENT_TRACE_SYSTEM_LOGGER_MODE 0x02000000
#endif
#ifndef PROCESS_TRACE_MODE_RAW_TIMESTAMP
#define PROCESS_TRACE_MODE_RAW_TIMESTAMP 0x00001000
#endif
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

namespace LatencyTest
{
	constexpr WCHAR SessionName[] = L"Process Lasso LatencyTest";
	constexpr WCHAR KernelLoggerOwnerValueName[] = L"LatencyTestOwnsKernelLogger";

	// verdict thresholds, in microseconds
	constexpr ULONGLONG WarningExecutionUs = 500;
	constexpr ULONGLONG BadExecutionUs = 2000;
	constexpr ULONGLONG WarningWakeUs = 1000;
	constexpr ULONGLONG BadWakeUs = 3000;
	// thread wakes are judged by how often they are slow, not by the slowest one: an idle PC shows an isolated 3-10 ms
	// wake now and then (waking a core from a deep idle state, the hypervisor's idle path) while a spinning thread on the
	// same CPUs never loses that much time. BadWakeUs or slower more often than this is Bad, any at all is Warning;
	// WarningWakeUs or slower more often than this is Warning. Rates use at least one minute, so early on they are counts.
	constexpr double FrequentWakesPerMinute = 6.0;

	constexpr size_t HistoryLengthSeconds = 300;	// per-second buckets kept for the graph
	constexpr ULONGLONG MatchDelaySeconds = 3;		// how far thread wake results lag behind (ETW delivers events late)
	constexpr int HistogramBuckets = 18;			// [0] < 1 us, [n] = 2^(n-1) .. 2^n - 1 us, last is everything above
	constexpr size_t SpikeListLength = 100;			// the longest ISR/DPC executions kept with their time, and the slowest wakes

	// kernel event classes (classic MOF providers of the SystemTraceProvider)
	constexpr GUID PerfInfoGuid = { 0xce1dbfb4, 0x137e, 0x4da6, { 0x87, 0xb0, 0x3f, 0x59, 0xaa, 0x10, 0x2c, 0xbc } };
	constexpr GUID ThreadGuid = { 0x3d6fa8d1, 0xfe05, 0x11d0, { 0x9d, 0xda, 0x00, 0xc0, 0x4f, 0xd7, 0xba, 0x7c } };
	constexpr GUID PageFaultGuid = { 0x3d6fa8d3, 0xfe05, 0x11d0, { 0x9d, 0xda, 0x00, 0xc0, 0x4f, 0xd7, 0xba, 0x7c } };
	constexpr GUID ProcessGuid = { 0x3d6fa8d0, 0xfe05, 0x11d0, { 0x9d, 0xda, 0x00, 0xc0, 0x4f, 0xd7, 0xba, 0x7c } };
	constexpr GUID SystemTraceGuid = { 0x9e814aad, 0x3204, 0x11d2, { 0x9a, 0x82, 0x00, 0x60, 0x08, 0xa8, 0x69, 0x39 } };
	constexpr GUID PrivateSessionGuid = { 0x6a3c1f52, 0x8d0e, 0x4b8f, { 0x9c, 0x21, 0x5e, 0x4f, 0x77, 0x0b, 0x2d, 0x93 } };

	// PerfInfo opcodes
	constexpr UCHAR OpcodeThreadedDpc = 66;
	constexpr UCHAR OpcodeIsr = 67;
	constexpr UCHAR OpcodeDpc = 68;
	constexpr UCHAR OpcodeTimerDpc = 69;
	constexpr UCHAR OpcodeIsrMsi = 50;
	// PageFault opcode
	constexpr UCHAR OpcodeHardFault = 32;
	// Thread opcodes
	constexpr UCHAR OpcodeReadyThread = 50;
	constexpr UCHAR OpcodeCSwitch = 36;
	constexpr UCHAR OpcodeThreadStart = 1;		// also Process Start
	constexpr UCHAR OpcodeThreadDCStart = 3;	// rundown at session start; also Process DCStart

	enum Verdict { VerdictUnknown, VerdictGood, VerdictWarning, VerdictBad };

	// diagnostics: a module's ISRs and DPCs by PerfInfo opcode (pltests -latmon), e.g. line-based vs MSI ISRs
	enum ExecutionOpcode { ExecutionOpcodeIsr, ExecutionOpcodeIsrMsi, ExecutionOpcodeDpc, ExecutionOpcodeThreadedDpc, ExecutionOpcodeTimerDpc, ExecutionOpcodeCount };

	inline int GetExecutionOpcode(const UCHAR nOpcode)
	{
		switch (nOpcode)
		{
		case OpcodeIsr: return ExecutionOpcodeIsr;
		case OpcodeIsrMsi: return ExecutionOpcodeIsrMsi;
		case OpcodeDpc: return ExecutionOpcodeDpc;
		case OpcodeThreadedDpc: return ExecutionOpcodeThreadedDpc;
		case OpcodeTimerDpc: return ExecutionOpcodeTimerDpc;
		default: return -1;
		}
	}

	struct OpcodeStats
	{
		ULONGLONG nCount[ExecutionOpcodeCount] = {};
		ULONGLONG nMaxTicks[ExecutionOpcodeCount] = {};
	};

	enum StartResult
	{
		StartOK,
		StartAccessDenied,		// not elevated
		StartKernelLoggerInUse,	// Windows 7: another tool owns "NT Kernel Logger"
		StartNoResources,		// Windows 8+: all system logger sessions are in use
		StartFailed,
	};

	struct ExecutionStats
	{
		ULONGLONG nCount = 0;
		ULONGLONG nTotalTicks = 0;
		ULONGLONG nMaxTicks = 0;
		ULONGLONG nOverWarning = 0;		// executions of WarningExecutionUs or longer
		ULONGLONG nOverBad = 0;			// executions of BadExecutionUs or longer
		ULONGLONG histogram[HistogramBuckets] = {};

		void Add(const ULONGLONG nTicks, const ULONGLONG nTicksPerUs, const ULONGLONG nWarningTicks, const ULONGLONG nBadTicks)
		{
			nCount++;
			nTotalTicks += nTicks;
			if (nTicks > nMaxTicks)
			{
				nMaxTicks = nTicks;
			}
			if (nTicks >= nWarningTicks)
			{
				nOverWarning++;
				if (nTicks >= nBadTicks)
				{
					nOverBad++;
				}
			}
			histogram[GetHistogramBucket(nTicksPerUs ? nTicks / nTicksPerUs : 0)]++;
		}

		void Merge(const ExecutionStats& o)
		{
			nCount += o.nCount;
			nTotalTicks += o.nTotalTicks;
			nMaxTicks = (std::max)(nMaxTicks, o.nMaxTicks);
			nOverWarning += o.nOverWarning;
			nOverBad += o.nOverBad;
			for (int n = 0; n < HistogramBuckets; n++)
			{
				histogram[n] += o.histogram[n];
			}
		}

		static int GetHistogramBucket(ULONGLONG nUs)
		{
			int nBucket = 0;
			while (nUs && nBucket < HistogramBuckets - 1)
			{
				nUs >>= 1;
				nBucket++;
			}
			return nBucket;
		}
	};

	struct ModuleStats
	{
		std::wstring strPath;	// Win32 path when it could be resolved, else the kernel's path
		std::wstring strName;	// file name, e.g. ndis.sys
		ULONGLONG nBase = 0;
		ULONGLONG nSize = 0;
		ExecutionStats isr;
		ExecutionStats dpc;
		OpcodeStats opcodes;
	};

	struct CPUStats
	{
		ExecutionStats isr;
		ExecutionStats dpc;
		ExecutionStats wake;	// thread wakes that ran on this CPU
	};

	// one of the longest ISR/DPC executions, or one of the slowest thread wakes, with when it happened (the Spikes tab)
	enum SpikeKind : UCHAR { SpikeIsr, SpikeDpc, SpikeWake };

	struct SpikeEvent
	{
		FILETIME ftTime = {};		// when it ended, UTC
		ULONGLONG nTicks = 0;		// how long it ran, or how long the wake took (QPC ticks)
		USHORT nProcessor = 0;
		UCHAR nKind = SpikeIsr;
		std::wstring strModule;		// the driver's file name (ISR/DPC); empty for a wake or an unknown module
		ULONGLONG nModuleBase = 0;
	};

	struct ProcessFaults
	{
		DWORD dwProcessId = 0;
		std::wstring strName;
		ULONGLONG nHardFaults = 0;
	};

	struct SecondBucket
	{
		ULONGLONG nMaxIsrTicks = 0;
		ULONGLONG nMaxDpcTicks = 0;
		ULONGLONG nMaxWakeTicks = 0;
		ULONGLONG nIsrTicks = 0;
		ULONGLONG nDpcTicks = 0;
		ULONG nIsrCount = 0;
		ULONG nDpcCount = 0;
	};

	struct Snapshot
	{
		ULONGLONG nFrequency = 1;		// QPC ticks per second
		ULONGLONG nElapsedTicks = 0;	// time spent running (paused time excluded)
		bool bRunning = false;
		bool bHardFaults = false;
		bool bThreadActivity = false;		// the session records thread activity (Monitor::GetThreadActivity)
		bool bHighResolutionTimer = false;	// false: the wake thread samples once per system timer tick (before Windows 10 1803)
		bool bKernelLogger = false;			// Windows 7 path
		ULONGLONG nEventsLost = 0;
		ULONGLONG nBuffersLost = 0;
		ULONGLONG nUnattributed = 0;		// ISRs/DPCs whose routine was in no known module (also counted in "Unknown")
		ExecutionStats isr;
		ExecutionStats dpc;
		ExecutionStats wake;
		ULONGLONG nHardFaults = 0;
		std::vector<ModuleStats> vModules;		// only modules with ISRs or DPCs
		std::vector<CPUStats> vCPUs;			// index = processor index
		std::vector<ProcessFaults> vProcesses;	// only with hard faults
		std::vector<SpikeEvent> vSpikes;		// the SpikeListLength longest executions and the slowest wakes, newest first
		std::vector<SecondBucket> vHistory;		// oldest first, the last entry is the current second
		ULONGLONG perfInfoOpcodes[256] = {};	// diagnostics: PerfInfo events seen, by opcode

		double ToMicroseconds(const ULONGLONG nTicks) const
		{
			return nFrequency ? static_cast<double>(nTicks) * 1000000.0 / static_cast<double>(nFrequency) : 0.0;
		}

		double ToMilliseconds(const ULONGLONG nTicks) const
		{
			return ToMicroseconds(nTicks) / 1000.0;
		}

		// percent of all CPU time spent in ISRs or DPCs over the elapsed time
		double GetPercentOfCPU(const ULONGLONG nTicks) const
		{
			const double dTotal = static_cast<double>(nElapsedTicks) * static_cast<double>(vCPUs.empty() ? 1 : vCPUs.size());
			return dTotal > 0 ? static_cast<double>(nTicks) * 100.0 / dTotal : 0.0;
		}

		// ISRs and DPCs: the longest single execution, since one long routine is a driver problem
		Verdict GetExecutionVerdict() const
		{
			if (isr.nCount + dpc.nCount == 0)
			{
				return VerdictUnknown;
			}
			const double dExec = ToMicroseconds((std::max)(isr.nMaxTicks, dpc.nMaxTicks));
			return dExec >= BadExecutionUs ? VerdictBad : dExec >= WarningExecutionUs ? VerdictWarning : VerdictGood;
		}

		// slow thread wakes per minute of measuring (at least one minute)
		double GetWakesPerMinute(const ULONGLONG nWakes) const
		{
			const double dMinutes = nFrequency ? static_cast<double>(nElapsedTicks) / static_cast<double>(nFrequency) / 60.0 : 0.0;
			return static_cast<double>(nWakes) / (std::max)(1.0, dMinutes);
		}

		// thread wakes: how often they are slow (FrequentWakesPerMinute)
		Verdict GetWakeVerdict() const
		{
			if (wake.nCount < 100)
			{
				return VerdictUnknown;
			}
			if (GetWakesPerMinute(wake.nOverBad) > FrequentWakesPerMinute)
			{
				return VerdictBad;
			}
			if (wake.nOverBad || GetWakesPerMinute(wake.nOverWarning) > FrequentWakesPerMinute)
			{
				return VerdictWarning;
			}
			return VerdictGood;
		}

		Verdict GetVerdict() const
		{
			return (std::max)(GetExecutionVerdict(), GetWakeVerdict());
		}

		// the module with the longest single ISR or DPC; nullptr if none
		const ModuleStats* GetWorstModule(bool* pbIsr = nullptr) const
		{
			const ModuleStats* pWorst = nullptr;
			ULONGLONG nWorst = 0;
			for (const auto& module : vModules)
			{
				if (module.isr.nMaxTicks > nWorst || module.dpc.nMaxTicks > nWorst)
				{
					pWorst = &module;
					const bool bIsr = module.isr.nMaxTicks >= module.dpc.nMaxTicks;
					nWorst = bIsr ? module.isr.nMaxTicks : module.dpc.nMaxTicks;
					if (pbIsr)
					{
						*pbIsr = bIsr;
					}
				}
			}
			return pWorst;
		}
	};

	//
	// helpers
	//

	inline bool IsWindows8OrLater()
	{
		OSVERSIONINFOEXW osvi = { sizeof(osvi) };
		osvi.dwMajorVersion = 6;
		osvi.dwMinorVersion = 2;
		DWORDLONG nMask = 0;
		VER_SET_CONDITION(nMask, VER_MAJORVERSION, VER_GREATER_EQUAL);
		VER_SET_CONDITION(nMask, VER_MINORVERSION, VER_GREATER_EQUAL);
		return FALSE != VerifyVersionInfoW(&osvi, VER_MAJORVERSION | VER_MINORVERSION, nMask);
	}

	// a processor's system-wide index (the ETW ProcessorIndex), from its group and number
	inline USHORT GetSystemProcessorIndex(const PROCESSOR_NUMBER& processor)
	{
		USHORT nIndex = processor.Number;
		for (WORD nGroup = 0; nGroup < processor.Group; nGroup++)
		{
			nIndex = static_cast<USHORT>(nIndex + GetActiveProcessorCount(nGroup));
		}
		return nIndex;
	}

	inline bool EnablePrivilege(const WCHAR* pwszPrivilege)
	{
		HANDLE hToken = nullptr;
		if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &hToken))
		{
			return false;
		}
		TOKEN_PRIVILEGES tp = {};
		tp.PrivilegeCount = 1;
		tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
		bool bResult = LookupPrivilegeValueW(nullptr, pwszPrivilege, &tp.Privileges[0].Luid)
			&& AdjustTokenPrivileges(hToken, FALSE, &tp, sizeof(tp), nullptr, nullptr) && ERROR_SUCCESS == GetLastError();
		CloseHandle(hToken);
		return bResult;
	}

	// \SystemRoot\..., \??\C:\..., \Windows\... to a Win32 path
	inline std::wstring KernelPathToWin32(const std::wstring& strPath)
	{
		WCHAR wszWindows[MAX_PATH] = {};
		GetWindowsDirectoryW(wszWindows, _countof(wszWindows));
		auto starts = [&](const WCHAR* pwszPrefix) { return 0 == _wcsnicmp(strPath.c_str(), pwszPrefix, wcslen(pwszPrefix)); };
		if (starts(L"\\SystemRoot\\"))
		{
			return std::wstring(wszWindows) + strPath.substr(11);
		}
		if (starts(L"\\??\\"))
		{
			return strPath.substr(4);
		}
		if (starts(L"\\Windows\\"))
		{
			return std::wstring(wszWindows) + strPath.substr(8);
		}
		if (strPath.find(L'\\') == std::wstring::npos)
		{
			return std::wstring(wszWindows) + L"\\System32\\drivers\\" + strPath;
		}
		return strPath;
	}

	// a file's FileDescription version resource, or empty
	inline std::wstring GetFileDescription(const std::wstring& strPath)
	{
		DWORD dwHandle = 0;
		const DWORD dwSize = GetFileVersionInfoSizeW(strPath.c_str(), &dwHandle);
		if (!dwSize)
		{
			return std::wstring();
		}
		std::vector<BYTE> vData(dwSize);
		if (!GetFileVersionInfoW(strPath.c_str(), 0, dwSize, vData.data()))
		{
			return std::wstring();
		}
		struct LangCodePage { WORD wLanguage; WORD wCodePage; } *pTranslations = nullptr;
		UINT nLength = 0;
		std::vector<std::wstring> vQueries;
		if (VerQueryValueW(vData.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&pTranslations), &nLength) && nLength >= sizeof(LangCodePage))
		{
			WCHAR wszQuery[64];
			swprintf_s(wszQuery, L"\\StringFileInfo\\%04x%04x\\FileDescription", pTranslations[0].wLanguage, pTranslations[0].wCodePage);
			vQueries.push_back(wszQuery);
		}
		vQueries.push_back(L"\\StringFileInfo\\040904b0\\FileDescription");
		vQueries.push_back(L"\\StringFileInfo\\040904e4\\FileDescription");
		for (const auto& strQuery : vQueries)
		{
			WCHAR* pwszValue = nullptr;
			if (VerQueryValueW(vData.data(), strQuery.c_str(), reinterpret_cast<void**>(&pwszValue), &nLength) && pwszValue && nLength > 1)
			{
				return std::wstring(pwszValue);
			}
		}
		return std::wstring();
	}

	// loaded kernel modules, sorted by base address; empty if kernel addresses are hidden from us
	struct KernelModule
	{
		ULONGLONG nBase;
		ULONGLONG nEnd;
		std::wstring strKernelPath;
		std::wstring strName;
	};

	inline std::vector<KernelModule> GetKernelModules()
	{
		struct RTL_PROCESS_MODULE_INFORMATION_
		{
			HANDLE Section;
			PVOID MappedBase;
			PVOID ImageBase;
			ULONG ImageSize;
			ULONG Flags;
			USHORT LoadOrderIndex;
			USHORT InitOrderIndex;
			USHORT LoadCount;
			USHORT OffsetToFileName;
			UCHAR FullPathName[256];
		};
		typedef LONG(NTAPI* NtQuerySystemInformation_t)(ULONG, PVOID, ULONG, PULONG);
		constexpr ULONG SystemModuleInformation = 11;

		std::vector<KernelModule> vModules;
		static const auto pNtQuerySystemInformation = reinterpret_cast<NtQuerySystemInformation_t>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation"));
		if (!pNtQuerySystemInformation)
		{
			return vModules;
		}
		std::vector<BYTE> vBuffer(256 * 1024);
		ULONG nNeeded = 0;
		LONG status = pNtQuerySystemInformation(SystemModuleInformation, vBuffer.data(), static_cast<ULONG>(vBuffer.size()), &nNeeded);
		if (status < 0 && nNeeded > vBuffer.size())
		{
			vBuffer.resize(nNeeded + 16 * 1024);
			status = pNtQuerySystemInformation(SystemModuleInformation, vBuffer.data(), static_cast<ULONG>(vBuffer.size()), &nNeeded);
		}
		if (status < 0)
		{
			return vModules;
		}
		const ULONG nCount = *reinterpret_cast<const ULONG*>(vBuffer.data());
		const auto* pModules = reinterpret_cast<const RTL_PROCESS_MODULE_INFORMATION_*>(vBuffer.data() + sizeof(ULONG_PTR));
		for (ULONG n = 0; n < nCount; n++)
		{
			const auto& info = pModules[n];
			if (!info.ImageBase || !info.ImageSize)
			{
				continue;
			}
			KernelModule module;
			module.nBase = reinterpret_cast<ULONG_PTR>(info.ImageBase);
			module.nEnd = module.nBase + info.ImageSize;
			const char* pszPath = reinterpret_cast<const char*>(info.FullPathName);
			const size_t nPathLength = strnlen(pszPath, sizeof(info.FullPathName));
			const int nWide = MultiByteToWideChar(CP_ACP, 0, pszPath, static_cast<int>(nPathLength), nullptr, 0);
			module.strKernelPath.resize(nWide);
			MultiByteToWideChar(CP_ACP, 0, pszPath, static_cast<int>(nPathLength), &module.strKernelPath[0], nWide);
			const size_t nSlash = module.strKernelPath.find_last_of(L'\\');
			module.strName = nSlash == std::wstring::npos ? module.strKernelPath : module.strKernelPath.substr(nSlash + 1);
			vModules.push_back(std::move(module));
		}
		std::sort(vModules.begin(), vModules.end(), [](const KernelModule& a, const KernelModule& b) { return a.nBase < b.nBase; });
		return vModules;
	}

	// stops a session, by name; returns true if one was running
	inline bool StopSessionByName(const WCHAR* pwszName)
	{
		std::vector<BYTE> vProperties(sizeof(EVENT_TRACE_PROPERTIES) + 2 * 1024 * sizeof(WCHAR));
		auto* pProperties = reinterpret_cast<EVENT_TRACE_PROPERTIES*>(vProperties.data());
		pProperties->Wnode.BufferSize = static_cast<ULONG>(vProperties.size());
		pProperties->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
		pProperties->LogFileNameOffset = sizeof(EVENT_TRACE_PROPERTIES) + 1024 * sizeof(WCHAR);
		return ERROR_SUCCESS == ControlTraceW(0, pwszName, pProperties, EVENT_TRACE_CONTROL_STOP);
	}

	// the Windows 8+ private session left running by a Process Lasso that ended without stopping it (uninstall, startup);
	// the Windows 7 kernel logger is only stopped if the marker under hkeyMarkerParent says we started it
	inline void StopStaleSession(const HKEY hkeyMarkerRoot = HKEY_CURRENT_USER, const WCHAR* pwszMarkerParent = nullptr)
	{
		StopSessionByName(SessionName);
		if (pwszMarkerParent)
		{
			HKEY hKey = nullptr;
			if (ERROR_SUCCESS == RegOpenKeyExW(hkeyMarkerRoot, pwszMarkerParent, 0, KEY_QUERY_VALUE | KEY_SET_VALUE, &hKey))
			{
				if (ERROR_SUCCESS == RegQueryValueExW(hKey, KernelLoggerOwnerValueName, nullptr, nullptr, nullptr, nullptr))
				{
					StopSessionByName(KERNEL_LOGGER_NAMEW);
					RegDeleteValueW(hKey, KernelLoggerOwnerValueName);
				}
				RegCloseKey(hKey);
			}
		}
	}

	//
	// exclusive execution time, like xperf and WPA: an ISR that interrupts a routine on the same CPU (or a DPC that
	// interrupts a threaded DPC) ends first, so its event arrives first; its time is taken out of the routine it
	// interrupted, since it is counted for its own driver. Keeps the latest executions per processor (start, end,
	// exclusive ticks); a routine with more nested ones than that keeps the rest in its time.
	//

	class NestedExecutions
	{
	public:
		// the exclusive ticks of a routine that ran on nProcessor from nStart to nEnd (QPC); records it for routines it
		// was nested in. Call in event order per processor.
		ULONGLONG GetExclusiveTicks(const USHORT nProcessor, const ULONGLONG nStart, const ULONGLONG nEnd)
		{
			if (nProcessor >= m_vRings.size())
			{
				m_vRings.resize(nProcessor + 1);
			}
			Ring& ring = m_vRings[nProcessor];
			ULONGLONG nNested = 0;
			for (size_t n = 1; n <= RingLength; n++)
			{
				const Entry& entry = ring.entries[(ring.nNext + RingLength - n) % RingLength];
				if (entry.nEnd <= nStart)
				{
					break;	// newest first: this one and every older one ended before this routine started
				}
				if (entry.nStart >= nStart && entry.nEnd <= nEnd)
				{
					nNested += entry.nTicks;
				}
			}
			const ULONGLONG nTicks = nEnd - nStart > nNested ? nEnd - nStart - nNested : 0;
			ring.entries[ring.nNext] = { nStart, nEnd, nTicks };
			ring.nNext = (ring.nNext + 1) % RingLength;
			return nTicks;
		}

		void Clear()
		{
			m_vRings.clear();
		}

	private:
		static constexpr size_t RingLength = 32;
		struct Entry
		{
			ULONGLONG nStart;
			ULONGLONG nEnd;
			ULONGLONG nTicks;
		};
		struct Ring
		{
			Entry entries[RingLength] = {};
			size_t nNext = 0;
		};
		std::vector<Ring> m_vRings;
	};

	//
	// Monitor
	//

	class Monitor
	{
	public:
		// pwszMarkerParent: an existing, non-volatile HKCU key for the Windows 7 kernel logger ownership marker (a volatile subkey)
		explicit Monitor(const WCHAR* pwszMarkerParent = L"Software\\ProcessLasso") : m_strMarkerParent(pwszMarkerParent ? pwszMarkerParent : L"")
		{
			InitializeSRWLock(&m_lock);
			LARGE_INTEGER li;
			QueryPerformanceFrequency(&li);
			m_nFrequency = static_cast<ULONGLONG>(li.QuadPart);
			m_nTicksPerUs = (std::max)(1ULL, m_nFrequency / 1000000);
			m_nWarningTicks = WarningExecutionUs * m_nFrequency / 1000000;
			m_nBadTicks = BadExecutionUs * m_nFrequency / 1000000;
			m_nWakeWarningTicks = WarningWakeUs * m_nFrequency / 1000000;
			m_nWakeBadTicks = BadWakeUs * m_nFrequency / 1000000;
			m_bWindows8 = IsWindows8OrLater();
			m_tracker.SetFrequency(m_nFrequency);
		}

		~Monitor()
		{
			Stop();
		}

		Monitor(const Monitor&) = delete;
		Monitor& operator=(const Monitor&) = delete;

		bool IsRunning() const
		{
			return m_bRunning;
		}

		DWORD GetLastError() const
		{
			return m_dwLastError;
		}

		// starts (or resumes) the session, consumer and timer wake threads; bThreadActivity adds context switch tracing
		// (GetThreadActivity)
		StartResult Start(const bool bHardFaults, const bool bThreadActivity = false)
		{
			if (m_bRunning)
			{
				return StartOK;
			}
			EnablePrivilege(SE_DEBUG_NAME);	// kernel module addresses are hidden without it on Windows 11 24H2+
			EnablePrivilege(SE_SYSTEM_PROFILE_NAME);
			RefreshModules(true);
			if (bThreadActivity)
			{
				// the threads that exist now; the session's start and rundown events add the rest
				SeedThreads();
			}

			const StartResult result = StartSession(bHardFaults, bThreadActivity);
			if (StartOK != result)
			{
				return result;
			}

			m_bHardFaults = bHardFaults;
			m_bThreadActivity = bThreadActivity;
			m_hStopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
			LARGE_INTEGER li;
			QueryPerformanceCounter(&li);
			{
				SRWLockExclusive lock(m_lock);
				m_nRunStart = static_cast<ULONGLONG>(li.QuadPart);
				if (bThreadActivity)
				{
					m_tracker.Enable(m_nElapsedBefore);
				}
			}
			m_bRunning = true;
			m_hConsumerThread = CreateThread(nullptr, 0, &Monitor::ConsumerThread, this, 0, nullptr);
			DWORD dwTimerThreadId = 0;
			m_hTimerThread = CreateThread(nullptr, 0, &Monitor::TimerThread, this, CREATE_SUSPENDED, &dwTimerThreadId);
			if (m_hTimerThread)
			{
				m_dwTimerThreadId = dwTimerThreadId;
				ResumeThread(m_hTimerThread);
			}
			if (!m_hConsumerThread || !m_hTimerThread)
			{
				m_dwLastError = ::GetLastError();
				Stop();
				return StartFailed;
			}
			return StartOK;
		}

		// stops the session and threads; the results are kept
		void Stop()
		{
			if (!m_bRunning && !m_hSession && !m_hConsumerThread && !m_hTimerThread)
			{
				return;
			}
			QueryLost();
			StopSession();
			if (m_hStopEvent)
			{
				SetEvent(m_hStopEvent);
			}
			for (HANDLE* phThread : { &m_hConsumerThread, &m_hTimerThread })
			{
				if (*phThread)
				{
					WaitForSingleObject(*phThread, 10000);
					CloseHandle(*phThread);
					*phThread = nullptr;
				}
			}
			if (m_hTrace && INVALID_PROCESSTRACE_HANDLE != m_hTrace)
			{
				CloseTrace(m_hTrace);
			}
			m_hTrace = INVALID_PROCESSTRACE_HANDLE;
			if (m_hStopEvent)
			{
				CloseHandle(m_hStopEvent);
				m_hStopEvent = nullptr;
			}
			if (m_bRunning)
			{
				LARGE_INTEGER li;
				QueryPerformanceCounter(&li);
				SRWLockExclusive lock(m_lock);
				MatchWakes(~0ULL);	// before the elapsed time moves on, so the history buckets line up
				// the threads still on their processors count up to the last event (the session has stopped)
				m_tracker.Disable(m_tracker.GetLatest());
				m_nElapsedBefore += static_cast<ULONGLONG>(li.QuadPart) - m_nRunStart;
				m_nRunStart = 0;
				m_setReady.clear();
				m_dqWakes.clear();
				m_nPreviousWake = 0;
			}
			m_dwTimerThreadId = 0;
			m_bRunning = false;
		}

		// clears the results; a running test keeps running
		void Reset()
		{
			LARGE_INTEGER li;
			QueryPerformanceCounter(&li);
			SRWLockExclusive lock(m_lock);
			m_isr = ExecutionStats();
			m_dpc = ExecutionStats();
			m_wake = ExecutionStats();
			for (auto& module : m_vModuleStats)
			{
				module.isr = ExecutionStats();
				module.dpc = ExecutionStats();
				module.opcodes = OpcodeStats();
			}
			m_vRetiredModules.clear();
			m_unknownModule.isr = ExecutionStats();
			m_unknownModule.dpc = ExecutionStats();
			m_unknownModule.opcodes = OpcodeStats();
			m_vCPUs.clear();
			m_nested.Clear();
			m_mapProcesses.clear();
			m_vExecutionSpikes.clear();
			m_vWakeSpikes.clear();
			m_nHardFaults = 0;
			m_nUnattributed = 0;
			m_dqHistory.clear();
			m_setReady.clear();
			m_dqWakes.clear();
			m_nPreviousWake = 0;
			m_nHistoryFirstSecond = 0;
			memset(m_perfInfoOpcodes, 0, sizeof(m_perfInfoOpcodes));
			m_nElapsedBefore = 0;
			m_nEventsLostBefore = m_nBuffersLostBefore = 0;
			m_nEventsLostBase = m_nEventsLostCurrent;
			m_nBuffersLostBase = m_nBuffersLostCurrent;
			if (m_bRunning)
			{
				m_nRunStart = static_cast<ULONGLONG>(li.QuadPart);
			}
			m_tracker.Clear(0);	// the elapsed time starts over at 0
		}

		// thread activity on one processor (nProcessor, a system-wide processor index) or on all of them (-1), over the last
		// nSeconds of the recording (0: all of it), busiest first, at most nMaxRows threads. Empty without bThreadActivity.
		ThreadActivity::QueryResult GetThreadActivity(const int nProcessor, const unsigned nSeconds, const size_t nMaxRows)
		{
			SRWLockShared lock(m_lock);
			return m_tracker.Query(nProcessor, nSeconds, nMaxRows);
		}

		// the drivers that make up GetThreadActivity's ISR (bIsr) or DPC row, for the same processor and period, busiest
		// first. A row's nModuleBase matches the nBase of a Snapshot module (0: no loaded driver).
		std::vector<ThreadActivity::DriverRow> GetThreadActivityDrivers(const int nProcessor, const unsigned nSeconds, const bool bIsr)
		{
			SRWLockShared lock(m_lock);
			return m_tracker.QueryDrivers(nProcessor, nSeconds, bIsr);
		}

		void GetSnapshot(Snapshot& snapshot)
		{
			if (m_bRunning)
			{
				QueryLost();
			}
			LARGE_INTEGER li;
			QueryPerformanceCounter(&li);
			SRWLockShared lock(m_lock);
			snapshot = Snapshot();
			snapshot.nFrequency = m_nFrequency;
			snapshot.nElapsedTicks = m_nElapsedBefore + (m_bRunning && m_nRunStart ? static_cast<ULONGLONG>(li.QuadPart) - m_nRunStart : 0);
			snapshot.bRunning = m_bRunning;
			snapshot.bHardFaults = m_bHardFaults;
			snapshot.bThreadActivity = m_bThreadActivity;
			snapshot.bHighResolutionTimer = m_bHighResolutionTimer;
			snapshot.bKernelLogger = !m_bWindows8;
			snapshot.nEventsLost = m_nEventsLostBefore + (m_nEventsLostCurrent - m_nEventsLostBase);
			snapshot.nBuffersLost = m_nBuffersLostBefore + (m_nBuffersLostCurrent - m_nBuffersLostBase);
			snapshot.nUnattributed = m_nUnattributed;
			snapshot.isr = m_isr;
			snapshot.dpc = m_dpc;
			snapshot.wake = m_wake;
			snapshot.nHardFaults = m_nHardFaults;
			for (const auto& module : m_vModuleStats)
			{
				if (module.isr.nCount || module.dpc.nCount)
				{
					snapshot.vModules.push_back(module);
				}
			}
			snapshot.vModules.insert(snapshot.vModules.end(), m_vRetiredModules.begin(), m_vRetiredModules.end());
			if (m_unknownModule.isr.nCount || m_unknownModule.dpc.nCount)
			{
				snapshot.vModules.push_back(m_unknownModule);
			}
			snapshot.vCPUs = m_vCPUs;
			const DWORD dwProcessors = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
			if (snapshot.vCPUs.size() < dwProcessors)
			{
				snapshot.vCPUs.resize(dwProcessors);
			}
			for (const auto& entry : m_mapProcesses)
			{
				snapshot.vProcesses.push_back(entry.second);
			}
			snapshot.vSpikes.reserve(m_vExecutionSpikes.size() + m_vWakeSpikes.size());
			snapshot.vSpikes.insert(snapshot.vSpikes.end(), m_vExecutionSpikes.begin(), m_vExecutionSpikes.end());
			snapshot.vSpikes.insert(snapshot.vSpikes.end(), m_vWakeSpikes.begin(), m_vWakeSpikes.end());
			std::sort(snapshot.vSpikes.begin(), snapshot.vSpikes.end(), [](const SpikeEvent& a, const SpikeEvent& b)
				{
					return CompareFileTime(&a.ftTime, &b.ftTime) > 0;
				});
			snapshot.vHistory.assign(m_dqHistory.begin(), m_dqHistory.end());
			memcpy(snapshot.perfInfoOpcodes, m_perfInfoOpcodes, sizeof(m_perfInfoOpcodes));
		}

	private:
		struct SRWLockExclusive
		{
			explicit SRWLockExclusive(SRWLOCK& lock) : m_lock(lock) { AcquireSRWLockExclusive(&m_lock); }
			~SRWLockExclusive() { ReleaseSRWLockExclusive(&m_lock); }
			SRWLOCK& m_lock;
		};

		struct SRWLockShared
		{
			explicit SRWLockShared(SRWLOCK& lock) : m_lock(lock) { AcquireSRWLockShared(&m_lock); }
			~SRWLockShared() { ReleaseSRWLockShared(&m_lock); }
			SRWLOCK& m_lock;
		};

		//
		// session
		//

		struct PropertiesBuffer
		{
			std::vector<BYTE> vData;
			EVENT_TRACE_PROPERTIES* Get() { return reinterpret_cast<EVENT_TRACE_PROPERTIES*>(vData.data()); }
		};

		static PropertiesBuffer MakeProperties()
		{
			PropertiesBuffer buffer;
			buffer.vData.resize(sizeof(EVENT_TRACE_PROPERTIES) + 2 * 1024 * sizeof(WCHAR));
			auto* p = buffer.Get();
			p->Wnode.BufferSize = static_cast<ULONG>(buffer.vData.size());
			p->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
			p->LogFileNameOffset = sizeof(EVENT_TRACE_PROPERTIES) + 1024 * sizeof(WCHAR);
			return buffer;
		}

		const WCHAR* GetSessionName() const
		{
			return m_bWindows8 ? SessionName : KERNEL_LOGGER_NAMEW;
		}

		StartResult StartSession(const bool bHardFaults, const bool bThreadActivity)
		{
			PropertiesBuffer buffer = MakeProperties();
			auto* p = buffer.Get();
			p->Wnode.Flags = WNODE_FLAG_TRACED_GUID;
			p->Wnode.ClientContext = 1;	// QPC
			p->Wnode.Guid = m_bWindows8 ? PrivateSessionGuid : SystemTraceGuid;
			p->LogFileMode = EVENT_TRACE_REAL_TIME_MODE | (m_bWindows8 ? EVENT_TRACE_SYSTEM_LOGGER_MODE : 0);
			p->BufferSize = 64;		// KB
			p->MinimumBuffers = 32;
			p->MaximumBuffers = 128;
			p->FlushTimer = 1;
			p->EnableFlags = EVENT_TRACE_FLAG_INTERRUPT | EVENT_TRACE_FLAG_DPC | EVENT_TRACE_FLAG_DISPATCHER | (bHardFaults ? EVENT_TRACE_FLAG_MEMORY_HARD_FAULTS : 0)
				| (bThreadActivity ? EVENT_TRACE_FLAG_CSWITCH | EVENT_TRACE_FLAG_PROCESS | EVENT_TRACE_FLAG_THREAD : 0);
			if (bThreadActivity)
			{
				// a context switch event per switch: busy many-core PCs make hundreds of thousands a second
				p->MaximumBuffers = 512;
			}

			if (m_bWindows8)
			{
				// one of ours left by a process that ended without stopping it
				StopSessionByName(SessionName);
			}
			else
			{
				StopStaleSession(HKEY_CURRENT_USER, m_strMarkerParent.empty() ? nullptr : m_strMarkerParent.c_str());
			}

			TRACEHANDLE hSession = 0;
			ULONG nResult = StartTraceW(&hSession, GetSessionName(), p);
			if (ERROR_SUCCESS != nResult)
			{
				m_dwLastError = nResult;
				switch (nResult)
				{
				case ERROR_ACCESS_DENIED:
					return StartAccessDenied;
				case ERROR_ALREADY_EXISTS:
					return m_bWindows8 ? StartFailed : StartKernelLoggerInUse;
				case ERROR_NO_SYSTEM_RESOURCES:
					return StartNoResources;
				default:
					return StartFailed;
				}
			}
			m_hSession = hSession;
			if (!m_bWindows8)
			{
				SetKernelLoggerMarker(true);
			}

			EVENT_TRACE_LOGFILEW logFile = {};
			logFile.LoggerName = const_cast<LPWSTR>(GetSessionName());
			logFile.ProcessTraceMode = PROCESS_TRACE_MODE_REAL_TIME | PROCESS_TRACE_MODE_EVENT_RECORD | PROCESS_TRACE_MODE_RAW_TIMESTAMP;
			logFile.EventRecordCallback = &Monitor::EventRecordCallback;
			logFile.Context = this;
			m_hTrace = OpenTraceW(&logFile);
			if (INVALID_PROCESSTRACE_HANDLE == m_hTrace)
			{
				m_dwLastError = ::GetLastError();
				StopSession();
				return StartFailed;
			}
			{
				SRWLockExclusive lock(m_lock);
				m_nEventsLostBase = m_nEventsLostCurrent = 0;
				m_nBuffersLostBase = m_nBuffersLostCurrent = 0;
			}
			return StartOK;
		}

		void StopSession()
		{
			if (!m_hSession)
			{
				return;
			}
			PropertiesBuffer buffer = MakeProperties();
			ControlTraceW(m_hSession, nullptr, buffer.Get(), EVENT_TRACE_CONTROL_STOP);
			m_hSession = 0;
			if (!m_bWindows8)
			{
				SetKernelLoggerMarker(false);
			}
			SRWLockExclusive lock(m_lock);
			m_nEventsLostBefore += m_nEventsLostCurrent - m_nEventsLostBase;
			m_nBuffersLostBefore += m_nBuffersLostCurrent - m_nBuffersLostBase;
			m_nEventsLostBase = m_nEventsLostCurrent = 0;
			m_nBuffersLostBase = m_nBuffersLostCurrent = 0;
		}

		void QueryLost()
		{
			if (!m_hSession)
			{
				return;
			}
			PropertiesBuffer buffer = MakeProperties();
			if (ERROR_SUCCESS == ControlTraceW(m_hSession, nullptr, buffer.Get(), EVENT_TRACE_CONTROL_QUERY))
			{
				SRWLockExclusive lock(m_lock);
				m_nEventsLostCurrent = buffer.Get()->EventsLost;
				m_nBuffersLostCurrent = buffer.Get()->RealTimeBuffersLost;
			}
		}

		void SetKernelLoggerMarker(const bool bSet)
		{
			if (m_strMarkerParent.empty())
			{
				return;
			}
			HKEY hKey = nullptr;
			if (ERROR_SUCCESS == RegCreateKeyExW(HKEY_CURRENT_USER, m_strMarkerParent.c_str(), 0, nullptr, REG_OPTION_NON_VOLATILE, KEY_SET_VALUE, nullptr, &hKey, nullptr))
			{
				if (bSet)
				{
					const DWORD dwValue = GetCurrentProcessId();
					RegSetValueExW(hKey, KernelLoggerOwnerValueName, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&dwValue), sizeof(dwValue));
				}
				else
				{
					RegDeleteValueW(hKey, KernelLoggerOwnerValueName);
				}
				RegCloseKey(hKey);
			}
		}

		//
		// consumer
		//

		static DWORD WINAPI ConsumerThread(LPVOID pParam)
		{
			Monitor* pThis = static_cast<Monitor*>(pParam);
			TRACEHANDLE hTrace = pThis->m_hTrace;
			ProcessTrace(&hTrace, 1, nullptr, nullptr);	// returns when the session stops
			return 0;
		}

		static VOID WINAPI EventRecordCallback(PEVENT_RECORD pEvent)
		{
			static_cast<Monitor*>(pEvent->UserContext)->OnEvent(pEvent);
		}

		static USHORT GetProcessorIndex(const EVENT_RECORD* pEvent)
		{
			return (pEvent->EventHeader.Flags & EVENT_HEADER_FLAG_PROCESSOR_INDEX) ? pEvent->BufferContext.ProcessorIndex : pEvent->BufferContext.ProcessorNumber;
		}

		static size_t GetPointerSize(const EVENT_RECORD* pEvent)
		{
			return (pEvent->EventHeader.Flags & EVENT_HEADER_FLAG_32_BIT_HEADER) ? 4 : 8;
		}

		static ULONGLONG ReadPointer(const BYTE* p, const size_t nSize)
		{
			if (4 == nSize)
			{
				ULONG n;
				memcpy(&n, p, sizeof(n));
				return n;
			}
			ULONGLONG n;
			memcpy(&n, p, sizeof(n));
			return n;
		}

		void OnEvent(const EVENT_RECORD* pEvent)
		{
			const UCHAR nOpcode = pEvent->EventHeader.EventDescriptor.Opcode;
			if (IsEqualGUID(pEvent->EventHeader.ProviderId, PerfInfoGuid))
			{
				InterlockedIncrement64(reinterpret_cast<volatile LONG64*>(&m_perfInfoOpcodes[nOpcode]));
				const int nExecutionOpcode = GetExecutionOpcode(nOpcode);
				if (nExecutionOpcode < 0)
				{
					return;
				}
				const bool bIsr = ExecutionOpcodeIsr == nExecutionOpcode || ExecutionOpcodeIsrMsi == nExecutionOpcode;
				// InitialTime (8 bytes), Routine (pointer) lead every ISR and DPC class
				const size_t nPointer = GetPointerSize(pEvent);
				if (pEvent->UserDataLength < 8 + nPointer)
				{
					return;
				}
				const BYTE* pData = static_cast<const BYTE*>(pEvent->UserData);
				ULONGLONG nInitialTime;
				memcpy(&nInitialTime, pData, sizeof(nInitialTime));
				const ULONGLONG nRoutine = ReadPointer(pData + 8, nPointer);
				const ULONGLONG nEnd = static_cast<ULONGLONG>(pEvent->EventHeader.TimeStamp.QuadPart);
				if (nEnd < nInitialTime || nEnd - nInitialTime > m_nFrequency)
				{
					return;	// clock mismatch or garbage; a real ISR/DPC never runs for a second
				}
				OnExecution(bIsr, nExecutionOpcode, nRoutine, nEnd - nInitialTime, nEnd, GetProcessorIndex(pEvent));
			}
			else if (IsEqualGUID(pEvent->EventHeader.ProviderId, PageFaultGuid) && OpcodeHardFault == nOpcode)
			{
				// InitialTime (8), ReadOffset (8), VirtualAddress (pointer), FileObject (pointer), TThreadId (4), ByteCount (4)
				const size_t nPointer = GetPointerSize(pEvent);
				const size_t nOffset = 16 + 2 * nPointer;
				if (pEvent->UserDataLength < nOffset + 4)
				{
					return;
				}
				ULONG nThreadId;
				memcpy(&nThreadId, static_cast<const BYTE*>(pEvent->UserData) + nOffset, sizeof(nThreadId));
				OnHardFault(nThreadId);
			}
			else if (m_bThreadActivity && IsEqualGUID(pEvent->EventHeader.ProviderId, ThreadGuid) && OpcodeCSwitch == nOpcode)
			{
				// NewThreadId (4 bytes), OldThreadId (4 bytes) lead the CSwitch class
				if (pEvent->UserDataLength < 8)
				{
					return;
				}
				ULONG nNewThreadId;
				memcpy(&nNewThreadId, pEvent->UserData, sizeof(nNewThreadId));
				OnContextSwitch(GetProcessorIndex(pEvent), static_cast<ULONGLONG>(pEvent->EventHeader.TimeStamp.QuadPart), nNewThreadId);
			}
			else if (m_bThreadActivity && IsEqualGUID(pEvent->EventHeader.ProviderId, ThreadGuid)
				&& (OpcodeThreadStart == nOpcode || OpcodeThreadDCStart == nOpcode))
			{
				// version 1 and later: ProcessId (4 bytes), TThreadId (4 bytes)
				if (pEvent->EventHeader.EventDescriptor.Version < 1 || pEvent->UserDataLength < 8)
				{
					return;
				}
				ULONG nProcessId, nThreadId;
				memcpy(&nProcessId, pEvent->UserData, sizeof(nProcessId));
				memcpy(&nThreadId, static_cast<const BYTE*>(pEvent->UserData) + 4, sizeof(nThreadId));
				SRWLockExclusive lock(m_lock);
				m_tracker.OnThread(nProcessId, nThreadId);
			}
			else if (m_bThreadActivity && IsEqualGUID(pEvent->EventHeader.ProviderId, ProcessGuid)
				&& (OpcodeThreadStart == nOpcode || OpcodeThreadDCStart == nOpcode))
			{
				DWORD dwProcessId = 0;
				std::wstring strName;
				if (ThreadActivity::ParseProcessEvent(static_cast<const BYTE*>(pEvent->UserData), pEvent->UserDataLength, GetPointerSize(pEvent),
					pEvent->EventHeader.EventDescriptor.Version, dwProcessId, strName))
				{
					SRWLockExclusive lock(m_lock);
					m_tracker.OnProcess(dwProcessId, strName);
				}
			}
			else if (IsEqualGUID(pEvent->EventHeader.ProviderId, ThreadGuid) && OpcodeReadyThread == nOpcode)
			{
				// TThreadId (4 bytes) leads the ReadyThread class
				const DWORD dwTimerThreadId = m_dwTimerThreadId;
				if (!dwTimerThreadId || pEvent->UserDataLength < 4)
				{
					return;
				}
				ULONG nThreadId;
				memcpy(&nThreadId, pEvent->UserData, sizeof(nThreadId));
				if (nThreadId == dwTimerThreadId)
				{
					SRWLockExclusive lock(m_lock);
					m_setReady.insert(static_cast<ULONGLONG>(pEvent->EventHeader.TimeStamp.QuadPart));
				}
			}
		}

		// index into m_vModuleStats, or -1; call with the lock held
		int FindModule(const ULONGLONG nAddress) const
		{
			auto it = std::upper_bound(m_vModules.begin(), m_vModules.end(), nAddress, [](const ULONGLONG n, const KernelModule& m) { return n < m.nBase; });
			if (it == m_vModules.begin())
			{
				return -1;
			}
			--it;
			return nAddress < it->nEnd ? static_cast<int>(it - m_vModules.begin()) : -1;
		}

		// reloads the module list (rate limited unless bForce), keeping the statistics of modules already seen
		void RefreshModules(const bool bForce)
		{
			const ULONGLONG nNow = GetTickCount64();
			if (!bForce)
			{
				SRWLockShared lock(m_lock);
				if (nNow - m_nLastModuleRefresh < (m_vModules.empty() ? 30000ULL : 2000ULL))
				{
					return;
				}
			}
			std::vector<KernelModule> vModules = GetKernelModules();
			SRWLockExclusive lock(m_lock);
			m_nLastModuleRefresh = nNow;
			std::vector<ModuleStats> vStats(vModules.size());
			for (size_t n = 0; n < vModules.size(); n++)
			{
				ModuleStats& stats = vStats[n];
				stats.strName = vModules[n].strName;
				stats.strPath = KernelPathToWin32(vModules[n].strKernelPath);
				stats.nBase = vModules[n].nBase;
				stats.nSize = vModules[n].nEnd - vModules[n].nBase;
				for (const auto& old : m_vModuleStats)
				{
					if (old.nBase == stats.nBase && 0 == _wcsicmp(old.strName.c_str(), stats.strName.c_str()))
					{
						stats.isr = old.isr;
						stats.dpc = old.dpc;
						stats.opcodes = old.opcodes;
						break;
					}
				}
			}
			// an unloaded module's results stay visible
			for (const auto& old : m_vModuleStats)
			{
				if ((old.isr.nCount || old.dpc.nCount) && std::none_of(vStats.begin(), vStats.end(),
					[&](const ModuleStats& s) { return s.nBase == old.nBase && 0 == _wcsicmp(s.strName.c_str(), old.strName.c_str()); }))
				{
					m_vRetiredModules.push_back(old);
				}
			}
			m_vModules = std::move(vModules);
			m_vModuleStats = std::move(vStats);
			if (m_unknownModule.strName.empty())
			{
				m_unknownModule.strName = L"?";
			}
		}

		CPUStats& GetCPU(const USHORT nProcessor)
		{
			if (nProcessor >= m_vCPUs.size())
			{
				m_vCPUs.resize(nProcessor + 1);
			}
			return m_vCPUs[nProcessor];
		}

		// keeps the SpikeListLength longest events of a list, longest first; an event shorter than every kept one costs one
		// compare. nTime is when the event ended (QPC); its wall clock time is now, less how long ago that was. Call with
		// the lock held.
		void AddSpike(std::vector<SpikeEvent>& vSpikes, const ULONGLONG nTicks, const ULONGLONG nTime, const USHORT nProcessor, const UCHAR nKind, const ModuleStats* pModule)
		{
			if (vSpikes.size() >= SpikeListLength && nTicks <= vSpikes.back().nTicks)
			{
				return;
			}
			FILETIME ftNow;
			GetSystemTimeAsFileTime(&ftNow);
			LARGE_INTEGER liNow;
			QueryPerformanceCounter(&liNow);
			const ULONGLONG nAgoTicks = static_cast<ULONGLONG>(liNow.QuadPart) > nTime ? static_cast<ULONGLONG>(liNow.QuadPart) - nTime : 0;
			const ULONGLONG nAgo100ns = m_nFrequency ? nAgoTicks / m_nFrequency * 10000000ULL + (nAgoTicks % m_nFrequency) * 10000000ULL / m_nFrequency : 0;
			ULARGE_INTEGER uli = { { ftNow.dwLowDateTime, ftNow.dwHighDateTime } };
			uli.QuadPart -= (std::min)(uli.QuadPart, nAgo100ns);
			SpikeEvent spike;
			spike.ftTime.dwLowDateTime = uli.LowPart;
			spike.ftTime.dwHighDateTime = uli.HighPart;
			spike.nTicks = nTicks;
			spike.nProcessor = nProcessor;
			spike.nKind = nKind;
			if (pModule)
			{
				spike.strModule = pModule->strName;
				spike.nModuleBase = pModule->nBase;
			}
			const auto it = std::upper_bound(vSpikes.begin(), vSpikes.end(), nTicks, [](const ULONGLONG n, const SpikeEvent& s) { return n > s.nTicks; });
			vSpikes.insert(it, std::move(spike));
			if (vSpikes.size() > SpikeListLength)
			{
				vSpikes.pop_back();
			}
		}

		// the history bucket for an event at nTime (QPC); call with the lock held
		SecondBucket* GetBucket(const ULONGLONG nTime)
		{
			if (!m_nRunStart || nTime < m_nRunStart)
			{
				return nullptr;
			}
			const ULONGLONG nSecond = (m_nElapsedBefore + (nTime - m_nRunStart)) / m_nFrequency;
			if (m_dqHistory.empty())
			{
				m_nHistoryFirstSecond = nSecond;
			}
			if (nSecond < m_nHistoryFirstSecond)
			{
				return nullptr;
			}
			while (m_nHistoryFirstSecond + m_dqHistory.size() <= nSecond)
			{
				m_dqHistory.emplace_back();
				if (m_dqHistory.size() > HistoryLengthSeconds)
				{
					m_dqHistory.pop_front();
					m_nHistoryFirstSecond++;
				}
			}
			return &m_dqHistory[static_cast<size_t>(nSecond - m_nHistoryFirstSecond)];
		}

		void OnExecution(const bool bIsr, const int nExecutionOpcode, const ULONGLONG nRoutine, ULONGLONG nTicks, const ULONGLONG nTime, const USHORT nProcessor)
		{
			bool bUnknown = false;
			{
				SRWLockExclusive lock(m_lock);
				nTicks = m_nested.GetExclusiveTicks(nProcessor, nTime - nTicks, nTime);

				const int nModule = FindModule(nRoutine);
				ModuleStats& module = nModule >= 0 ? m_vModuleStats[nModule] : m_unknownModule;
				bUnknown = nModule < 0;
				CPUStats& cpu = GetCPU(nProcessor);
				module.opcodes.nCount[nExecutionOpcode]++;
				module.opcodes.nMaxTicks[nExecutionOpcode] = (std::max)(module.opcodes.nMaxTicks[nExecutionOpcode], nTicks);
				if (bIsr)
				{
					module.isr.Add(nTicks, m_nTicksPerUs, m_nWarningTicks, m_nBadTicks);
					cpu.isr.Add(nTicks, m_nTicksPerUs, m_nWarningTicks, m_nBadTicks);
					m_isr.Add(nTicks, m_nTicksPerUs, m_nWarningTicks, m_nBadTicks);
				}
				else
				{
					module.dpc.Add(nTicks, m_nTicksPerUs, m_nWarningTicks, m_nBadTicks);
					cpu.dpc.Add(nTicks, m_nTicksPerUs, m_nWarningTicks, m_nBadTicks);
					m_dpc.Add(nTicks, m_nTicksPerUs, m_nWarningTicks, m_nBadTicks);
				}
				if (bUnknown)
				{
					m_nUnattributed++;
				}
				ULONGLONG nElapsed = 0;
				if (m_tracker.IsEnabled() && GetElapsed(nTime, nElapsed))
				{
					m_tracker.OnInterrupt(nProcessor, nElapsed, nTicks, bIsr, bUnknown ? 0 : module.nBase);
				}
				AddSpike(m_vExecutionSpikes, nTicks, nTime, nProcessor, bIsr ? SpikeIsr : SpikeDpc, bUnknown ? nullptr : &module);
				if (SecondBucket* pBucket = GetBucket(nTime))
				{
					if (bIsr)
					{
						pBucket->nIsrCount++;
						pBucket->nIsrTicks += nTicks;
						pBucket->nMaxIsrTicks = (std::max)(pBucket->nMaxIsrTicks, nTicks);
					}
					else
					{
						pBucket->nDpcCount++;
						pBucket->nDpcTicks += nTicks;
						pBucket->nMaxDpcTicks = (std::max)(pBucket->nMaxDpcTicks, nTicks);
					}
				}
			}
			if (bUnknown)
			{
				// a driver loaded after the last refresh; the next events from it are attributed
				RefreshModules(false);
			}
		}

		// a QPC event time as elapsed ticks of the recording; false if it is from before the current run. Call with the lock held.
		bool GetElapsed(const ULONGLONG nTime, ULONGLONG& nElapsed) const
		{
			if (!m_nRunStart || nTime < m_nRunStart)
			{
				return false;
			}
			nElapsed = m_nElapsedBefore + (nTime - m_nRunStart);
			return true;
		}

		void OnContextSwitch(const USHORT nProcessor, const ULONGLONG nTime, const DWORD dwNewThreadId)
		{
			bool bSeed = false;
			{
				SRWLockExclusive lock(m_lock);
				// a thread that started before the session and was missed by the rundown and the seed list: read the list again
				// (at most every 2 seconds), then count it
				if (!m_tracker.IsThreadKnown(dwNewThreadId) && GetTickCount64() - m_nLastSeed >= 2000)
				{
					bSeed = true;
				}
				else
				{
					ULONGLONG nElapsed = 0;
					if (GetElapsed(nTime, nElapsed))
					{
						m_tracker.OnSwitch(nProcessor, nElapsed, dwNewThreadId);
					}
					return;
				}
			}
			SeedThreads();
			SRWLockExclusive lock(m_lock);
			ULONGLONG nElapsed = 0;
			if (GetElapsed(nTime, nElapsed))
			{
				m_tracker.OnSwitch(nProcessor, nElapsed, dwNewThreadId);
			}
		}

		// the processes and threads that exist now (SystemProcessInformation: no process or thread is opened)
		void SeedThreads()
		{
			std::vector<std::pair<DWORD, DWORD>> vThreads;
			std::vector<std::pair<DWORD, std::wstring>> vProcesses;
			ThreadActivity::ReadSystemThreads(vThreads, vProcesses);
			SRWLockExclusive lock(m_lock);
			m_nLastSeed = GetTickCount64();
			for (const auto& process : vProcesses)
			{
				m_tracker.OnProcess(process.first, process.second);
			}
			for (const auto& thread : vThreads)
			{
				m_tracker.OnThread(thread.first, thread.second);
			}
		}

		DWORD GetProcessIdOfThreadCached(const DWORD dwThreadId)
		{
			auto it = m_mapThreadToProcess.find(dwThreadId);
			if (it != m_mapThreadToProcess.end())
			{
				return it->second;
			}
			if (m_mapThreadToProcess.size() > 16384)
			{
				m_mapThreadToProcess.clear();
			}
			DWORD dwProcessId = static_cast<DWORD>(-1);
			if (HANDLE hThread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, dwThreadId))
			{
				dwProcessId = GetProcessIdOfThread(hThread);
				CloseHandle(hThread);
			}
			m_mapThreadToProcess[dwThreadId] = dwProcessId;
			return dwProcessId;
		}

		static std::wstring GetProcessName(const DWORD dwProcessId)
		{
			if (0 == dwProcessId)
			{
				return L"Idle";
			}
			if (4 == dwProcessId)
			{
				return L"System";
			}
			std::wstring strName;
			if (HANDLE hProcess = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, dwProcessId))
			{
				WCHAR wszPath[MAX_PATH * 2] = {};
				DWORD dwLength = _countof(wszPath);
				if (QueryFullProcessImageNameW(hProcess, 0, wszPath, &dwLength))
				{
					const WCHAR* pwszName = wcsrchr(wszPath, L'\\');
					strName = pwszName ? pwszName + 1 : wszPath;
				}
				CloseHandle(hProcess);
			}
			return strName;
		}

		void OnHardFault(const DWORD dwThreadId)
		{
			// only the consumer thread touches the thread map, so the lookups run without the lock
			const DWORD dwProcessId = GetProcessIdOfThreadCached(dwThreadId);
			bool bNew = false;
			{
				SRWLockExclusive lock(m_lock);
				m_nHardFaults++;
				auto it = m_mapProcesses.find(dwProcessId);
				if (it == m_mapProcesses.end())
				{
					bNew = true;
				}
				else
				{
					it->second.nHardFaults++;
				}
			}
			if (bNew)
			{
				ProcessFaults entry;
				entry.dwProcessId = dwProcessId;
				entry.strName = static_cast<DWORD>(-1) == dwProcessId ? std::wstring() : GetProcessName(dwProcessId);
				entry.nHardFaults = 1;
				SRWLockExclusive lock(m_lock);
				auto result = m_mapProcesses.emplace(dwProcessId, entry);
				if (!result.second)
				{
					result.first->second.nHardFaults++;
				}
			}
		}

		//
		// timer wake latency
		//

		static DWORD WINAPI TimerThread(LPVOID pParam)
		{
			static_cast<Monitor*>(pParam)->TimerLoop();
			return 0;
		}

		void TimerLoop()
		{
			// the high resolution timer samples about 1000 times a second; without it (before Windows 10 1803) the wait
			// ends on the next system timer tick, which only lowers the sample rate
			HANDLE hTimer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
			m_bHighResolutionTimer = nullptr != hTimer;
			if (!hTimer)
			{
				hTimer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
				if (!hTimer)
				{
					return;
				}
			}
			SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
			// Windows 10 1709+ power-throttles (EcoQoS) threads of a process whose windows are not visible, e.g. minimized or in
			// a disconnected session; audio threads are not throttled, so opt this one out explicitly. Older Windows has no
			// SetThreadInformation or ThreadPowerThrottling (3), and the call fails harmlessly.
			typedef BOOL(WINAPI* SetThreadInformationFn)(HANDLE, int, LPVOID, DWORD);
			if (const auto pSetThreadInformation = reinterpret_cast<SetThreadInformationFn>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadInformation")))
			{
				struct { ULONG Version; ULONG ControlMask; ULONG StateMask; } throttling = { 1, 0x1, 0 };	// THREAD_POWER_THROTTLING_EXECUTION_SPEED off
				pSetThreadInformation(GetCurrentThread(), 3, &throttling, sizeof(throttling));
			}
			const HANDLE hHandles[] = { m_hStopEvent, hTimer };
			for (;;)
			{
				LARGE_INTEGER liDue;
				liDue.QuadPart = -10000;	// 1 ms, relative
				if (!SetWaitableTimer(hTimer, &liDue, 0, nullptr, nullptr, FALSE))
				{
					break;
				}
				if (WAIT_OBJECT_0 + 1 != WaitForMultipleObjects(_countof(hHandles), hHandles, FALSE, INFINITE))
				{
					break;
				}
				LARGE_INTEGER liWake;
				QueryPerformanceCounter(&liWake);
				PROCESSOR_NUMBER processor = {};
				GetCurrentProcessorNumberEx(&processor);
				SRWLockExclusive lock(m_lock);
				m_dqWakes.push_back({ static_cast<ULONGLONG>(liWake.QuadPart), GetSystemProcessorIndex(processor) });
				MatchWakes(static_cast<ULONGLONG>(liWake.QuadPart) - (std::min)(static_cast<ULONGLONG>(liWake.QuadPart), MatchDelaySeconds * m_nFrequency));
			}
			CancelWaitableTimer(hTimer);
			CloseHandle(hTimer);
		}

		// pairs each wake of the wake thread (up to nHorizon, QPC) with the last ReadyThread event before it; call with the lock held.
		// ETW delivers events from per-processor buffers, late and out of order, so a wake is only paired once every event up to
		// its time has arrived: MatchDelaySeconds behind while running, and all of them once the session has stopped.
		void MatchWakes(const ULONGLONG nHorizon)
		{
			while (!m_dqWakes.empty() && m_dqWakes.front().nTime <= nHorizon)
			{
				const PendingWake wake = m_dqWakes.front();
				m_dqWakes.pop_front();
				auto itAfter = m_setReady.upper_bound(wake.nTime);
				if (itAfter != m_setReady.begin())
				{
					const ULONGLONG nReady = *std::prev(itAfter);
					// a ready event at or before the previous wake belongs to that wake: this one's was lost
					if (nReady > m_nPreviousWake)
					{
						const ULONGLONG nLatency = wake.nTime - nReady;
						m_wake.Add(nLatency, m_nTicksPerUs, m_nWakeWarningTicks, m_nWakeBadTicks);
						GetCPU(wake.nProcessor).wake.Add(nLatency, m_nTicksPerUs, m_nWakeWarningTicks, m_nWakeBadTicks);
						AddSpike(m_vWakeSpikes, nLatency, wake.nTime, wake.nProcessor, SpikeWake, nullptr);
						if (SecondBucket* pBucket = GetBucket(wake.nTime))
						{
							pBucket->nMaxWakeTicks = (std::max)(pBucket->nMaxWakeTicks, nLatency);
						}
					}
				}
				m_setReady.erase(m_setReady.begin(), itAfter);
				m_nPreviousWake = wake.nTime;
			}
			// without ready events (not delivered) the wakes would pile up
			while (m_dqWakes.size() > 16384)
			{
				m_dqWakes.pop_front();
			}
		}

		SRWLOCK m_lock;
		std::wstring m_strMarkerParent;
		bool m_bWindows8 = true;
		volatile bool m_bRunning = false;
		bool m_bHardFaults = false;
		volatile bool m_bThreadActivity = false;	// the session records context switches (set before the consumer starts)
		volatile bool m_bHighResolutionTimer = true;
		volatile DWORD m_dwTimerThreadId = 0;
		DWORD m_dwLastError = 0;

		TRACEHANDLE m_hSession = 0;
		TRACEHANDLE m_hTrace = INVALID_PROCESSTRACE_HANDLE;
		HANDLE m_hConsumerThread = nullptr;
		HANDLE m_hTimerThread = nullptr;
		HANDLE m_hStopEvent = nullptr;

		ULONGLONG m_nFrequency = 1;
		ULONGLONG m_nTicksPerUs = 1;
		ULONGLONG m_nWarningTicks = 0;
		ULONGLONG m_nBadTicks = 0;
		ULONGLONG m_nWakeWarningTicks = 0;
		ULONGLONG m_nWakeBadTicks = 0;

		// guarded by m_lock
		ULONGLONG m_nRunStart = 0;		// QPC when the current run started, 0 when stopped
		ULONGLONG m_nElapsedBefore = 0;	// running time of earlier runs
		std::vector<KernelModule> m_vModules;
		std::vector<ModuleStats> m_vModuleStats;	// parallel to m_vModules
		std::vector<ModuleStats> m_vRetiredModules;	// unloaded modules with results (reported as is)
		ModuleStats m_unknownModule;
		std::vector<CPUStats> m_vCPUs;
		NestedExecutions m_nested;				// guarded by m_lock
		std::map<DWORD, ProcessFaults> m_mapProcesses;
		std::vector<SpikeEvent> m_vExecutionSpikes;	// the longest ISRs/DPCs, longest first (AddSpike)
		std::vector<SpikeEvent> m_vWakeSpikes;		// the slowest thread wakes, slowest first
		ExecutionStats m_isr;
		ExecutionStats m_dpc;
		ExecutionStats m_wake;
		ULONGLONG m_nHardFaults = 0;
		ULONGLONG m_nUnattributed = 0;
		std::deque<SecondBucket> m_dqHistory;
		ULONGLONG m_nHistoryFirstSecond = 0;
		ULONGLONG m_perfInfoOpcodes[256] = {};
		ULONGLONG m_nEventsLostCurrent = 0, m_nEventsLostBase = 0, m_nEventsLostBefore = 0;
		ULONGLONG m_nBuffersLostCurrent = 0, m_nBuffersLostBase = 0, m_nBuffersLostBefore = 0;

		ULONGLONG m_nLastModuleRefresh = 0;	// guarded by m_lock
		struct PendingWake
		{
			ULONGLONG nTime;
			USHORT nProcessor;
		};
		std::multiset<ULONGLONG> m_setReady;	// guarded by m_lock: ReadyThread times of the wake thread, not yet paired
		std::deque<PendingWake> m_dqWakes;		// guarded by m_lock: wakes not yet paired
		ULONGLONG m_nPreviousWake = 0;			// guarded by m_lock
		ThreadActivity::Tracker m_tracker;		// guarded by m_lock
		ULONGLONG m_nLastSeed = 0;				// guarded by m_lock: GetTickCount64 of the last SeedThreads

		// consumer thread only
		std::unordered_map<DWORD, DWORD> m_mapThreadToProcess;
	};
}
