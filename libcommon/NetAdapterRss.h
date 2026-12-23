#pragma once

// Receive Side Scaling (RSS) state of network adapters, read only.
//
// An adapter with RSS on spreads received traffic over a set of processors itself, so its interrupt affinity policy
// (InterruptAffinityPolicy.h) may not decide where that work runs. The state comes from the same WMI class as
// Get-NetAdapterRss (root\StandardCimv2, MSFT_NetAdapterRssSettingData; Windows 8 and later), which reports what the
// adapter is using. The *RSS keywords in the adapter's registry key are only what it was asked for: a Hyper-V adapter
// with *RssMaxProcNumber 63 and *NumRssQueues 16 was using processors 0 to 14 and 8 queues.

#include <windows.h>
#include <cfgmgr32.h>
#include <objbase.h>
#include <oleauto.h>
#include <wbemidl.h>
#include <string>
#include <vector>
#include <map>
#include <set>
#include <algorithm>
#include <cwctype>

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "cfgmgr32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")

namespace NetAdapterRss
{
	typedef std::pair<USHORT, USHORT> Processor;	// group, number in the group

	struct Settings
	{
		bool bEnabled = false;		// on for the adapter and for Windows (ApplyGlobalState)
		bool bHasRange = false;		// some adapters report no range
		Processor base;				// the range the adapter may choose from
		Processor maximum;
		DWORD nMaxProcessors = 0;
		DWORD nQueues = 0;
		std::set<Processor> setProcessors;	// in the indirection table: where received traffic is processed now; can be empty
	};

	// by interface GUID, upper case with braces. An adapter that does not report RSS has no entry.
	typedef std::map<std::wstring, Settings> SettingsByInterface;

	// RSS can also be switched off for all of Windows (Get-NetOffloadGlobalSetting, "netsh int tcp show global"), which the
	// adapters' own settings do not show: then it is off for every adapter
	inline void ApplyGlobalState(SettingsByInterface& mapSettings, const bool bGlobalEnabled)
	{
		if (!bGlobalEnabled)
		{
			for (auto& entry : mapSettings)
			{
				entry.second.bEnabled = false;
			}
		}
	}

	namespace Detail
	{
		template <typename T> class ComPtr
		{
			T* m_p = nullptr;
		public:
			ComPtr() {}
			~ComPtr() { if (m_p) m_p->Release(); }
			ComPtr(const ComPtr&) = delete;
			ComPtr& operator=(const ComPtr&) = delete;
			T** Receive() { if (m_p) { m_p->Release(); m_p = nullptr; } return &m_p; }
			T* operator->() const { return m_p; }
			T* Get() const { return m_p; }
		};

		struct Bstr
		{
			BSTR bstr;
			explicit Bstr(const WCHAR* pwsz) : bstr(SysAllocString(pwsz)) {}
			~Bstr() { SysFreeString(bstr); }
			Bstr(const Bstr&) = delete;
			Bstr& operator=(const Bstr&) = delete;
		};

		struct Variant
		{
			VARIANT v;
			Variant() { VariantInit(&v); }
			~Variant() { VariantClear(&v); }
			Variant(const Variant&) = delete;
			Variant& operator=(const Variant&) = delete;
		};

		inline std::wstring Upper(std::wstring str)
		{
			std::transform(str.begin(), str.end(), str.begin(), [](wchar_t wc) { return static_cast<wchar_t>(std::towupper(wc)); });
			return str;
		}

		// WMI returns uint8 as VT_UI1, and uint16 and uint32 as VT_I4
		inline bool GetNumber(IWbemClassObject* pObject, const WCHAR* pwszName, DWORD& nOut)
		{
			Variant value;
			if (FAILED(pObject->Get(pwszName, 0, &value.v, nullptr, nullptr)))
			{
				return false;
			}
			switch (value.v.vt)
			{
			case VT_UI1: nOut = value.v.bVal; return true;
			case VT_I2: nOut = static_cast<USHORT>(value.v.iVal); return true;
			case VT_I4: nOut = static_cast<DWORD>(value.v.lVal); return true;
			default: return false;
			}
		}

		// false if the object has no processor number; a missing group is group 0
		inline bool GetProcessor(IWbemClassObject* pObject, const WCHAR* pwszGroup, const WCHAR* pwszNumber, Processor& processor)
		{
			DWORD nGroup = 0;
			DWORD nNumber = 0;
			GetNumber(pObject, pwszGroup, nGroup);
			if (!GetNumber(pObject, pwszNumber, nNumber))
			{
				return false;
			}
			processor = Processor(static_cast<USHORT>(nGroup), static_cast<USHORT>(nNumber));
			return true;
		}

		inline void GetIndirectionTable(IWbemClassObject* pObject, std::set<Processor>& setOut)
		{
			Variant value;
			if (FAILED(pObject->Get(L"IndirectionTable", 0, &value.v, nullptr, nullptr)) || (VT_ARRAY | VT_UNKNOWN) != value.v.vt || !value.v.parray)
			{
				return;
			}
			long nLower = 0;
			long nUpper = -1;
			if (FAILED(SafeArrayGetLBound(value.v.parray, 1, &nLower)) || FAILED(SafeArrayGetUBound(value.v.parray, 1, &nUpper)))
			{
				return;
			}
			for (long nI = nLower; nI <= nUpper; nI++)
			{
				ComPtr<IUnknown> unknown;
				ComPtr<IWbemClassObject> entry;
				Processor processor;
				if (SUCCEEDED(SafeArrayGetElement(value.v.parray, &nI, unknown.Receive())) && unknown.Get()
					&& SUCCEEDED(unknown->QueryInterface(__uuidof(IWbemClassObject), reinterpret_cast<void**>(entry.Receive())))
					&& GetProcessor(entry.Get(), L"ProcessorGroup", L"ProcessorNumber", processor))
				{
					setOut.insert(processor);
				}
			}
		}

		// runs fnObject for each instance of the class; false if WMI could not answer in full
		template <typename FN> inline bool ForEachInstance(IWbemServices* pServices, const WCHAR* pwszQuery, FN fnObject)
		{
			ComPtr<IEnumWbemClassObject> results;
			const Bstr bstrLanguage(L"WQL");
			const Bstr bstrQuery(pwszQuery);
			if (FAILED(pServices->ExecQuery(bstrLanguage.bstr, bstrQuery.bstr, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr, results.Receive()))
				|| FAILED(CoSetProxyBlanket(results.Get(), RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr, RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE)))
			{
				return false;
			}
			const long TimeoutMs = 15000;
			for (;;)
			{
				ComPtr<IWbemClassObject> object;
				ULONG nReturned = 0;
				const HRESULT hr = results->Next(TimeoutMs, 1, object.Receive(), &nReturned);
				if (WBEM_S_FALSE == hr)
				{
					return true;
				}
				if (WBEM_S_NO_ERROR != hr || !nReturned)
				{
					return false;	// an error, or WBEM_S_TIMEDOUT
				}
				fnObject(object.Get());
			}
		}

		inline bool ReadAll(SettingsByInterface& mapOut)
		{
			ComPtr<IWbemLocator> locator;
			ComPtr<IWbemServices> services;
			const Bstr bstrNamespace(L"root\\StandardCimv2");
			if (FAILED(CoCreateInstance(__uuidof(WbemLocator), nullptr, CLSCTX_INPROC_SERVER, __uuidof(IWbemLocator), reinterpret_cast<void**>(locator.Receive())))
				|| FAILED(locator->ConnectServer(bstrNamespace.bstr, nullptr, nullptr, nullptr, WBEM_FLAG_CONNECT_USE_MAX_WAIT, nullptr, nullptr, services.Receive()))
				|| FAILED(CoSetProxyBlanket(services.Get(), RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr, RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE)))
			{
				return false;
			}
			if (!ForEachInstance(services.Get(), L"SELECT * FROM MSFT_NetAdapterRssSettingData", [&mapOut](IWbemClassObject* pObject)
				{
					Variant id;
					Variant enabled;
					if (FAILED(pObject->Get(L"InstanceID", 0, &id.v, nullptr, nullptr)) || VT_BSTR != id.v.vt || !id.v.bstrVal
						|| FAILED(pObject->Get(L"Enabled", 0, &enabled.v, nullptr, nullptr)) || VT_BOOL != enabled.v.vt)
					{
						return;
					}
					Settings settings;
					settings.bEnabled = VARIANT_FALSE != enabled.v.boolVal;
					const bool bHasBase = GetProcessor(pObject, L"BaseProcessorGroup", L"BaseProcessorNumber", settings.base);
					const bool bHasMaximum = GetProcessor(pObject, L"MaxProcessorGroup", L"MaxProcessorNumber", settings.maximum);
					settings.bHasRange = bHasBase && bHasMaximum;
					GetNumber(pObject, L"MaxProcessors", settings.nMaxProcessors);
					GetNumber(pObject, L"NumberOfReceiveQueues", settings.nQueues);
					GetIndirectionTable(pObject, settings.setProcessors);
					mapOut[Upper(id.v.bstrVal)] = settings;
				}))
			{
				return false;
			}
			// 0 is off, 1 on; taken as on when it can't be read
			DWORD nGlobal = 1;
			ForEachInstance(services.Get(), L"SELECT * FROM MSFT_NetOffloadGlobalSetting", [&nGlobal](IWbemClassObject* pObject)
				{
					GetNumber(pObject, L"ReceiveSideScaling", nGlobal);
				});
			ApplyGlobalState(mapOut, 0 != nGlobal);
			return true;
		}
	}

	// reads every adapter that reports RSS; false if WMI could not answer (then nothing is known about any adapter).
	// It can take a while, so call it on a worker thread: it sets up COM for the thread it runs on, multithreaded.
	inline bool Query(SettingsByInterface& mapOut)
	{
		mapOut.clear();
		const HRESULT hrInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
		if (FAILED(hrInit))
		{
			return false;
		}
		const bool bRead = Detail::ReadAll(mapOut);
		CoUninitialize();
		if (!bRead)
		{
			mapOut.clear();
		}
		return bRead;
	}

	// the interface GUID of a network device (NetCfgInstanceId in its driver key), upper case; empty if it has none
	inline std::wstring GetInterfaceGuid(const std::wstring& strInstanceId)
	{
		DEVINST devInst = 0;
		HKEY hKey = nullptr;
		if (CR_SUCCESS != CM_Locate_DevNodeW(&devInst, const_cast<DEVINSTID_W>(strInstanceId.c_str()), CM_LOCATE_DEVNODE_NORMAL)
			|| CR_SUCCESS != CM_Open_DevNode_Key(devInst, KEY_QUERY_VALUE, 0, RegDisposition_OpenExisting, &hKey, CM_REGISTRY_SOFTWARE))
		{
			return std::wstring();
		}
		WCHAR wszGuid[64] = {};
		DWORD dwSize = sizeof(wszGuid);
		const LSTATUS status = RegGetValueW(hKey, nullptr, L"NetCfgInstanceId", RRF_RT_REG_SZ, nullptr, wszGuid, &dwSize);
		RegCloseKey(hKey);
		return ERROR_SUCCESS == status ? Detail::Upper(wszGuid) : std::wstring();
	}
}
