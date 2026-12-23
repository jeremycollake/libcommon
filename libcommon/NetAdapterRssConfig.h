#pragma once

// Receive Side Scaling (RSS) settings of a network adapter: what it is asked to use. NetAdapterRss.h reads what it does use.
//
// The settings are the standardized keywords in the adapter's driver key (HKLM\SYSTEM\CurrentControlSet\Control\Class\
// {4d36e972-e325-11ce-bfc1-08002be10318}\NNNN), decimal numbers as REG_SZ, read when the adapter starts:
//   *RSS (0 off, 1 on), *RssBaseProcNumber and *RssMaxProcNumber (first and last CPU, in group 0), *NumRssQueues
// The driver's INF describes the ones it supports under Ndi\Params\<keyword> (choices or limits, and the default).
//
// They are written here directly, not through Set-NetAdapterRss: that restarts the adapter once per value, skips values
// that match the running state while other changes wait, and can't put back the original type and bytes.

#include "InterruptAffinityPolicy.h"
#include "NetAdapterRss.h"

namespace NetAdapterRss
{
	using InterruptAffinityPolicy::RawValue;

	enum ConfigValue { ConfigEnabled, ConfigBaseProcessor, ConfigMaxProcessor, ConfigQueues, ConfigValueCount };

	// what the driver's INF says about one setting
	struct Parameter
	{
		bool bPresent = false;			// described, with choices or limits
		std::vector<DWORD> vChoices;	// the allowed values, for an enum
		DWORD nMin = 0;					// the limits otherwise
		DWORD nMax = 0;
		DWORD nStep = 1;
		bool bHasDefault = false;
		DWORD nDefault = 0;

		bool Allows(DWORD nValue) const
		{
			if (!bPresent)
			{
				return false;
			}
			if (!vChoices.empty())
			{
				return vChoices.end() != std::find(vChoices.begin(), vChoices.end(), nValue);
			}
			return nValue >= nMin && nValue <= nMax && 0 == (nValue - nMin) % nStep;
		}
	};

	struct Config
	{
		std::wstring strInterfaceGuid;	// NetCfgInstanceId; a reinstalled adapter gets a new one
		RawValue values[ConfigValueCount];
		Parameter parameters[ConfigValueCount];

		// false if the value is absent or is not a decimal REG_SZ
		bool GetValue(ConfigValue value, DWORD& nOut) const;
		// Whether the value can be offered for editing. On or off and the queue count need the driver's description; the range
		// works without one (Intel X520). A value in another form is left alone.
		bool IsEditable(ConfigValue value) const
		{
			DWORD nValue = 0;
			return (!values[value].bPresent || GetValue(value, nValue))
				&& (parameters[value].bPresent || ConfigBaseProcessor == value || ConfigMaxProcessor == value);
		}
	};

	// the values to change; the others stay as they are
	struct ConfigChange
	{
		struct Value
		{
			bool bChange = false;
			bool bDelete = false;
			DWORD nValue = 0;
		};
		Value values[ConfigValueCount];

		void Set(ConfigValue value, DWORD nValue)
		{
			values[value].bChange = true;
			values[value].bDelete = false;
			values[value].nValue = nValue;
		}
		// the default in the driver's description, or no value if it has none
		void SetDefault(ConfigValue value, const Config& config)
		{
			Set(value, config.parameters[value].nDefault);
			values[value].bDelete = !config.parameters[value].bHasDefault;
		}
	};

	namespace Detail
	{
		const WCHAR* const ConfigValueNames[ConfigValueCount] = { L"*RSS", L"*RssBaseProcNumber", L"*RssMaxProcNumber", L"*NumRssQueues" };

		// decimal digits only
		inline bool ParseNumber(const WCHAR* pwsz, DWORD& nOut)
		{
			ULONGLONG nValue = 0;
			if (!*pwsz)
			{
				return false;
			}
			for (; *pwsz; pwsz++)
			{
				if (*pwsz < L'0' || *pwsz > L'9')
				{
					return false;
				}
				nValue = nValue * 10 + (*pwsz - L'0');
				if (nValue > MAXDWORD)
				{
					return false;
				}
			}
			nOut = static_cast<DWORD>(nValue);
			return true;
		}

		inline bool ParseNumber(const RawValue& value, DWORD& nOut)
		{
			if (!value.bPresent || REG_SZ != value.dwType || value.data.size() % sizeof(WCHAR))
			{
				return false;
			}
			std::wstring str(value.data.size() / sizeof(WCHAR), 0);
			if (!str.empty())
			{
				memcpy(&str[0], value.data.data(), value.data.size());
			}
			return ParseNumber(str.c_str(), nOut);
		}

		inline RawValue MakeNumber(DWORD nValue)
		{
			const std::wstring str = std::to_wstring(nValue);
			const BYTE* pBytes = reinterpret_cast<const BYTE*>(str.c_str());
			RawValue value;
			value.bPresent = true;
			value.dwType = REG_SZ;
			value.data.assign(pBytes, pBytes + (str.size() + 1) * sizeof(WCHAR));
			return value;
		}

		inline bool ReadNumber(HKEY hKey, const WCHAR* pwszSubkey, const WCHAR* pwszValue, DWORD& nOut)
		{
			RawValue value;
			return InterruptAffinityPolicy::Detail::ReadRawValue(hKey, pwszSubkey, pwszValue, value) && ParseNumber(value, nOut);
		}

		inline void ReadParameter(HKEY hKey, const WCHAR* pwszName, Parameter& parameter)
		{
			parameter = Parameter();
			const std::wstring strSubkey = std::wstring(L"Ndi\\Params\\") + pwszName;
			HKEY hEnum = nullptr;
			if (ERROR_SUCCESS == RegOpenKeyExW(hKey, (strSubkey + L"\\enum").c_str(), 0, KEY_QUERY_VALUE, &hEnum))
			{
				// the value names are the choices, the data is their text
				WCHAR wszName[32];
				LSTATUS status = ERROR_SUCCESS;
				for (DWORD nIndex = 0; ERROR_NO_MORE_ITEMS != status; nIndex++)
				{
					DWORD cchName = _countof(wszName);
					DWORD nChoice = 0;
					status = RegEnumValueW(hEnum, nIndex, wszName, &cchName, nullptr, nullptr, nullptr, nullptr);
					if (ERROR_SUCCESS == status && ParseNumber(wszName, nChoice))
					{
						parameter.vChoices.push_back(nChoice);
					}
					else if (ERROR_SUCCESS != status && ERROR_MORE_DATA != status)
					{
						break;
					}
				}
				RegCloseKey(hEnum);
				std::sort(parameter.vChoices.begin(), parameter.vChoices.end());
				parameter.bPresent = !parameter.vChoices.empty();
			}
			else if (ReadNumber(hKey, strSubkey.c_str(), L"min", parameter.nMin) && ReadNumber(hKey, strSubkey.c_str(), L"max", parameter.nMax))
			{
				if (!ReadNumber(hKey, strSubkey.c_str(), L"step", parameter.nStep) || !parameter.nStep)
				{
					parameter.nStep = 1;
				}
				parameter.bPresent = parameter.nMin <= parameter.nMax;
			}
			DWORD nDefault = 0;
			if (ReadNumber(hKey, strSubkey.c_str(), L"default", nDefault) && parameter.Allows(nDefault))
			{
				parameter.bHasDefault = true;
				parameter.nDefault = nDefault;
			}
		}
	}

	inline bool Config::GetValue(ConfigValue value, DWORD& nOut) const
	{
		return Detail::ParseNumber(values[value], nOut);
	}

	// opens the adapter's driver key. ERROR_NOT_FOUND: the device, or its driver key, is gone from the system.
	typedef LSTATUS (*OpenConfigKeyFunction)(const std::wstring& strInstanceId, REGSAM samDesired, HKEY& hKey);

	inline LSTATUS OpenConfigKey(const std::wstring& strInstanceId, REGSAM samDesired, HKEY& hKey)
	{
		hKey = nullptr;
		InterruptAffinityPolicy::Detail::SingleDevice dev(strInstanceId);
		if (!dev.IsValid())
		{
			return ERROR_NOT_FOUND;
		}
		const HKEY hOpened = SetupDiOpenDevRegKey(dev.hDevInfo, &dev.devInfo, DICS_FLAG_GLOBAL, 0, DIREG_DRV, samDesired);
		if (INVALID_HANDLE_VALUE == hOpened)
		{
			const DWORD dwError = GetLastError();
			return (ERROR_KEY_DOES_NOT_EXIST == dwError || ERROR_FILE_NOT_FOUND == dwError) ? ERROR_NOT_FOUND : static_cast<LSTATUS>(dwError);
		}
		hKey = hOpened;
		return ERROR_SUCCESS;
	}

	// the settings as stored, which can differ from what the adapter uses until it restarts; ERROR_NOT_FOUND also if the device
	// is not a network adapter
	inline LSTATUS ReadConfig(const std::wstring& strInstanceId, Config& config, OpenConfigKeyFunction pfnOpen = OpenConfigKey)
	{
		config = Config();
		HKEY hKey = nullptr;
		LSTATUS status = pfnOpen(strInstanceId, KEY_READ, hKey);
		if (ERROR_SUCCESS != status)
		{
			return status;
		}
		WCHAR wszGuid[64] = {};
		DWORD dwSize = sizeof(wszGuid);
		status = RegGetValueW(hKey, nullptr, L"NetCfgInstanceId", RRF_RT_REG_SZ, nullptr, wszGuid, &dwSize);
		if (ERROR_SUCCESS == status)
		{
			config.strInterfaceGuid = Detail::Upper(wszGuid);
			for (size_t nI = 0; nI < ConfigValueCount; nI++)
			{
				InterruptAffinityPolicy::Detail::ReadRawValue(hKey, nullptr, Detail::ConfigValueNames[nI], config.values[nI]);
				Detail::ReadParameter(hKey, Detail::ConfigValueNames[nI], config.parameters[nI]);
			}
		}
		RegCloseKey(hKey);
		return ERROR_FILE_NOT_FOUND == status ? ERROR_NOT_FOUND : status;
	}

	// writes the values exactly (type and bytes) and deletes the absent ones; requires elevation unless they are there already
	inline LSTATUS WriteConfigValues(const std::wstring& strInstanceId, const RawValue (&values)[ConfigValueCount], OpenConfigKeyFunction pfnOpen = OpenConfigKey)
	{
		Config stored;
		LSTATUS status = ReadConfig(strInstanceId, stored, pfnOpen);
		if (ERROR_SUCCESS != status || std::equal(std::begin(values), std::end(values), std::begin(stored.values)))
		{
			return status;
		}
		HKEY hKey = nullptr;
		status = pfnOpen(strInstanceId, KEY_READ | KEY_WRITE, hKey);
		if (ERROR_SUCCESS != status)
		{
			return status;
		}
		for (size_t nI = 0; nI < ConfigValueCount && ERROR_SUCCESS == status; nI++)
		{
			if (stored.values[nI] != values[nI])
			{
				status = InterruptAffinityPolicy::Detail::WriteOrDelete(hKey, L"", Detail::ConfigValueNames[nI], values[nI].bPresent, values[nI].dwType,
					values[nI].data.data(), static_cast<DWORD>(values[nI].data.size()));
			}
		}
		RegCloseKey(hKey);
		return status;
	}

	//
	// the CPU range
	//

	struct ProcessorLayout
	{
		WORD nGroups = 0;
		DWORD nProcessors = 0;				// in group 0
		std::set<DWORD> setFirstThreads;	// the first thread of each core, in group 0
	};

	inline bool GetProcessorLayout(ProcessorLayout& layout)
	{
		layout = ProcessorLayout();
		DWORD dwSize = 0;
		GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &dwSize);
		std::vector<BYTE> buffer(dwSize);
		if (!dwSize || !GetLogicalProcessorInformationEx(RelationProcessorCore, reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data()), &dwSize))
		{
			return false;
		}
		for (DWORD nOffset = 0; nOffset < dwSize;)
		{
			const auto* pInfo = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data() + nOffset);
			const GROUP_AFFINITY& core = pInfo->Processor.GroupMask[0];
			if (0 == core.Group)
			{
				for (DWORD nCpu = 0; nCpu < sizeof(KAFFINITY) * 8; nCpu++)
				{
					if (core.Mask & (static_cast<KAFFINITY>(1) << nCpu))
					{
						layout.setFirstThreads.insert(nCpu);
						break;
					}
				}
			}
			nOffset += pInfo->Size;
		}
		layout.nGroups = GetActiveProcessorGroupCount();
		layout.nProcessors = GetActiveProcessorCount(0);
		return layout.nGroups && layout.nProcessors && !layout.setFirstThreads.empty();
	}

	enum RangeCheck
	{
		RangeValid,
		RangeReversed,			// the first CPU is above the last
		RangeNoSuchProcessor,	// this PC, or the driver's limits, do not have that CPU
		RangeNoCore,			// no first thread of a core in it
		RangeManyGroups,		// PCs with more than one processor group: the range is not offered
	};

	// RSS uses the first thread of each core in the range
	inline DWORD CountCores(DWORD nBase, DWORD nMaximum, const ProcessorLayout& layout)
	{
		return static_cast<DWORD>(std::count_if(layout.setFirstThreads.begin(), layout.setFirstThreads.end(),
			[nBase, nMaximum](DWORD nCpu) { return nCpu >= nBase && nCpu <= nMaximum; }));
	}

	// Windows and drivers accept a bad range and can then use a CPU outside it (an X520 used CPU 18 for 17 to 17, and 32 for
	// 31 to 16 on a 64 thread PC), so it has to be checked before it is written
	inline RangeCheck CheckRange(DWORD nBase, DWORD nMaximum, const ProcessorLayout& layout, const Config& config)
	{
		if (1 != layout.nGroups)
		{
			return RangeManyGroups;
		}
		if (nBase > nMaximum)
		{
			return RangeReversed;
		}
		const Parameter& base = config.parameters[ConfigBaseProcessor];
		const Parameter& maximum = config.parameters[ConfigMaxProcessor];
		if (nMaximum >= layout.nProcessors || (base.bPresent && !base.Allows(nBase)) || (maximum.bPresent && !maximum.Allows(nMaximum)))
		{
			return RangeNoSuchProcessor;
		}
		return CountCores(nBase, nMaximum, layout) ? RangeValid : RangeNoCore;
	}

	// The original RSS settings of each changed adapter, one subkey per device as in InterruptAffinityPolicy::BackupStore. A key
	// of its own: versions that do not know RSS delete a device's whole interrupt backup when they restore it, and the RSS
	// originals would go with it. Requires elevation to write.
	const WCHAR* const SharedConfigBackupRootKey = L"Software\\Bitsum\\NetAdapterRssBackup";

	class ConfigBackupStore
	{
		std::wstring m_strRootKey;

		static std::wstring GetDeviceKey(const std::wstring& strRootKey, std::wstring strInstanceId)
		{
			std::replace(strInstanceId.begin(), strInstanceId.end(), L'\\', L'#');
			return strRootKey + L"\\" + strInstanceId;
		}
		// deletes the device's subkey, and the root with the last one
		static bool RemoveKey(const std::wstring& strRootKey, const std::wstring& strInstanceId)
		{
			const LSTATUS status = RegDeleteKeyW(HKEY_LOCAL_MACHINE, GetDeviceKey(strRootKey, strInstanceId).c_str());
			if (ERROR_SUCCESS == status)
			{
				InterruptAffinityPolicy::Detail::DeleteKeyIfEmpty(HKEY_LOCAL_MACHINE, strRootKey.c_str());
			}
			return ERROR_SUCCESS == status || ERROR_FILE_NOT_FOUND == status;
		}
		std::wstring GetWaitingRootKey() const { return m_strRootKey + L"Waiting"; }
	public:
		struct Backup
		{
			std::wstring strInterfaceGuid;
			RawValue values[ConfigValueCount];
			bool bQueuesAllowed = false;	// whether the driver's description allowed the saved queue count
		};

		explicit ConfigBackupStore(const WCHAR* pwszRootKey) : m_strRootKey(pwszRootKey) {}

		bool Load(const std::wstring& strInstanceId, Backup& backup) const
		{
			backup = Backup();
			HKEY hKey = nullptr;
			if (ERROR_SUCCESS != RegOpenKeyExW(HKEY_LOCAL_MACHINE, GetDeviceKey(m_strRootKey, strInstanceId).c_str(), 0, KEY_QUERY_VALUE, &hKey))
			{
				return false;
			}
			using namespace InterruptAffinityPolicy::Detail;
			// PresentValues has a bit for each value the adapter had. It is written last, so a backup without it is incomplete,
			// and then the adapter was not changed yet.
			DWORD dwPresent = 0;
			DWORD dwQueuesAllowed = 0;
			WCHAR wszGuid[64] = {};
			DWORD dwSize = sizeof(wszGuid);
			bool bLoaded = ReadDword(hKey, nullptr, L"PresentValues", dwPresent)
				&& ERROR_SUCCESS == RegGetValueW(hKey, nullptr, L"NetCfgInstanceId", RRF_RT_REG_SZ, nullptr, wszGuid, &dwSize);
			for (size_t nI = 0; nI < ConfigValueCount && bLoaded; nI++)
			{
				bLoaded = !(dwPresent & (1u << nI)) || ReadRawValue(hKey, nullptr, NetAdapterRss::Detail::ConfigValueNames[nI], backup.values[nI]);
			}
			backup.bQueuesAllowed = ReadDword(hKey, nullptr, L"QueuesAllowed", dwQueuesAllowed) && dwQueuesAllowed;
			backup.strInterfaceGuid = wszGuid;
			RegCloseKey(hKey);
			return bLoaded;
		}

		bool Has(const std::wstring& strInstanceId) const
		{
			Backup backup;
			return Load(strInstanceId, backup);
		}

		bool Save(const std::wstring& strInstanceId, const Config& original)
		{
			// starts from an empty key, so an incomplete or outdated backup leaves nothing behind
			HKEY hKey = nullptr;
			if (!RemoveKey(m_strRootKey, strInstanceId)
				|| ERROR_SUCCESS != RegCreateKeyExW(HKEY_LOCAL_MACHINE, GetDeviceKey(m_strRootKey, strInstanceId).c_str(), 0, nullptr, REG_OPTION_NON_VOLATILE, KEY_SET_VALUE | KEY_QUERY_VALUE, nullptr, &hKey, nullptr))
			{
				return false;
			}
			const auto writeString = [hKey](const WCHAR* pwszName, const std::wstring& str)
			{
				return RegSetValueExW(hKey, pwszName, 0, REG_SZ, reinterpret_cast<const BYTE*>(str.c_str()), static_cast<DWORD>((str.size() + 1) * sizeof(WCHAR)));
			};
			const auto writeDword = [hKey](const WCHAR* pwszName, DWORD dw)
			{
				return RegSetValueExW(hKey, pwszName, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&dw), sizeof(dw));
			};
			DWORD nQueues = 0;
			const bool bQueuesAllowed = original.GetValue(ConfigQueues, nQueues) && original.parameters[ConfigQueues].Allows(nQueues);
			LSTATUS status = writeString(L"InstanceId", strInstanceId);
			status = (ERROR_SUCCESS == status) ? writeString(L"NetCfgInstanceId", original.strInterfaceGuid) : status;
			status = (ERROR_SUCCESS == status) ? writeDword(L"QueuesAllowed", bQueuesAllowed ? 1 : 0) : status;
			DWORD dwPresent = 0;
			for (size_t nI = 0; nI < ConfigValueCount && ERROR_SUCCESS == status; nI++)
			{
				const RawValue& value = original.values[nI];
				if (value.bPresent)
				{
					dwPresent |= 1u << nI;
					status = RegSetValueExW(hKey, Detail::ConfigValueNames[nI], 0, value.dwType, value.data.data(), static_cast<DWORD>(value.data.size()));
				}
			}
			status = (ERROR_SUCCESS == status) ? writeDword(L"PresentValues", dwPresent) : status;
			RegCloseKey(hKey);
			if (ERROR_SUCCESS != status)
			{
				Remove(strInstanceId);
				return false;
			}
			return true;
		}

		bool Remove(const std::wstring& strInstanceId) { return RemoveKey(m_strRootKey, strInstanceId); }

		// instance ids of every device with a complete backup
		std::vector<std::wstring> List() const
		{
			std::vector<std::wstring> vInstanceIds = InterruptAffinityPolicy::BackupStore(m_strRootKey.c_str()).List();
			vInstanceIds.erase(std::remove_if(vInstanceIds.begin(), vInstanceIds.end(), [this](const std::wstring& strInstanceId) { return !Has(strInstanceId); }), vInstanceIds.end());
			return vInstanceIds;
		}

		// Whether settings written here still wait for the adapter to restart. The mark is a volatile key, so a reboot clears it;
		// a restart from elsewhere (Device Manager) does not.
		bool IsWaiting(const std::wstring& strInstanceId) const
		{
			return InterruptAffinityPolicy::Detail::KeyExists(HKEY_LOCAL_MACHINE, GetDeviceKey(GetWaitingRootKey(), strInstanceId).c_str());
		}
		void SetWaiting(const std::wstring& strInstanceId, bool bWaiting)
		{
			if (!bWaiting)
			{
				RemoveKey(GetWaitingRootKey(), strInstanceId);
				return;
			}
			// the parent first and not volatile: a volatile key can't hold the backups
			HKEY hKey = nullptr;
			const std::wstring strParent = m_strRootKey.substr(0, m_strRootKey.rfind(L'\\'));
			if (ERROR_SUCCESS == RegCreateKeyExW(HKEY_LOCAL_MACHINE, strParent.c_str(), 0, nullptr, REG_OPTION_NON_VOLATILE, KEY_QUERY_VALUE, nullptr, &hKey, nullptr))
			{
				RegCloseKey(hKey);
				if (ERROR_SUCCESS == RegCreateKeyExW(HKEY_LOCAL_MACHINE, GetDeviceKey(GetWaitingRootKey(), strInstanceId).c_str(), 0, nullptr, REG_OPTION_VOLATILE, KEY_QUERY_VALUE, nullptr, &hKey, nullptr))
				{
					RegCloseKey(hKey);
				}
			}
		}
	};

	//
	// apply / restore, together with the interrupt settings
	//

	// what a restore did with a queue count that the driver, updated since, no longer allows
	enum QueuesRestored
	{
		QueuesAsSaved,
		QueuesSetToDefault,		// the driver's default was written
		QueuesDeleted,			// the driver has no default: the value was deleted
	};

	struct ApplyOutcome : InterruptAffinityPolicy::ApplyOutcome
	{
		QueuesRestored queues = QueuesAsSaved;	// only a restore sets it
		DWORD nQueues = 0;						// for QueuesSetToDefault
	};

	// with pChange, writes that change; without it, restores the original
	class ConfigPart : public InterruptAffinityPolicy::SettingsPart
	{
		ConfigBackupStore& m_store;
		const std::wstring m_strInstanceId;
		const bool m_bRestore;
		const ConfigChange m_change;
		const OpenConfigKeyFunction m_pfnOpen;
		Config m_previous;
		RawValue m_original[ConfigValueCount];
		RawValue m_new[ConfigValueCount];
		QueuesRestored m_queues = QueuesAsSaved;
		bool m_bHasBackup = false;
		bool m_bNewBackup = false;
		bool m_bWasWaiting = false;		// the previous values were never in use

		static bool IsEqual(const RawValue (&a)[ConfigValueCount], const RawValue (&b)[ConfigValueCount]) { return std::equal(std::begin(a), std::end(a), std::begin(b)); }

		// whether a stored value means what the change asks for
		static bool IsSame(const RawValue& value, const ConfigChange::Value& change)
		{
			DWORD nValue = 0;
			return change.bDelete ? !value.bPresent : (Detail::ParseNumber(value, nValue) && nValue == change.nValue);
		}
		LSTATUS PrepareChange()
		{
			for (size_t nI = 0; nI < ConfigValueCount; nI++)
			{
				const ConfigValue value = static_cast<ConfigValue>(nI);
				const ConfigChange::Value& change = m_change.values[nI];
				m_new[nI] = m_previous.values[nI];
				if (!change.bChange || IsSame(m_previous.values[nI], change))
				{
					// a value that means the original in another form gets its exact form back
					if (change.bChange && IsSame(m_original[nI], change))
					{
						m_new[nI] = m_original[nI];
					}
					continue;
				}
				if (!m_previous.IsEditable(value))
				{
					return ERROR_NOT_SUPPORTED;
				}
				if (IsSame(m_original[nI], change))
				{
					m_new[nI] = m_original[nI];
					continue;
				}
				if (!change.bDelete && m_previous.parameters[nI].bPresent && !m_previous.parameters[nI].Allows(change.nValue))
				{
					return ERROR_INVALID_PARAMETER;
				}
				m_new[nI] = change.bDelete ? RawValue() : Detail::MakeNumber(change.nValue);
			}
			return ERROR_SUCCESS;
		}
		void PrepareRestore(bool bQueuesWereAllowed)
		{
			std::copy(std::begin(m_original), std::end(m_original), std::begin(m_new));
			const Parameter& parameter = m_previous.parameters[ConfigQueues];
			DWORD nQueues = 0;
			if (bQueuesWereAllowed && parameter.bPresent && Detail::ParseNumber(m_original[ConfigQueues], nQueues) && !parameter.Allows(nQueues))
			{
				m_queues = parameter.bHasDefault ? QueuesSetToDefault : QueuesDeleted;
				m_new[ConfigQueues] = parameter.bHasDefault ? Detail::MakeNumber(parameter.nDefault) : RawValue();
			}
		}
	public:
		ConfigPart(ConfigBackupStore& store, const std::wstring& strInstanceId, const ConfigChange* pChange, OpenConfigKeyFunction pfnOpen)
			: m_store(store), m_strInstanceId(strInstanceId), m_bRestore(!pChange), m_change(pChange ? *pChange : ConfigChange()), m_pfnOpen(pfnOpen) {}

		bool Prepare(LSTATUS& nError) override
		{
			ConfigBackupStore::Backup backup;
			m_bHasBackup = m_store.Load(m_strInstanceId, backup);
			const LSTATUS status = ReadConfig(m_strInstanceId, m_previous, m_pfnOpen);
			if (ERROR_NOT_FOUND == status || (ERROR_SUCCESS == status && m_bHasBackup && backup.strInterfaceGuid != m_previous.strInterfaceGuid))
			{
				// the adapter was removed, or installed again with new settings: the saved values are not its originals, and
				// nothing written before waits any more
				m_store.Remove(m_strInstanceId);
				m_store.SetWaiting(m_strInstanceId, false);
				m_bHasBackup = false;
			}
			m_bWasWaiting = m_store.IsWaiting(m_strInstanceId);
			if (m_bRestore && ERROR_NOT_FOUND == status)
			{
				return true;	// nothing to restore; the interrupt settings may still have something
			}
			if (ERROR_SUCCESS != status)
			{
				nError = status;
				return false;
			}
			const RawValue (&original)[ConfigValueCount] = m_bHasBackup ? backup.values : m_previous.values;
			std::copy(std::begin(original), std::end(original), std::begin(m_original));
			if (m_bRestore)
			{
				PrepareRestore(m_bHasBackup && backup.bQueuesAllowed);
				return true;
			}
			nError = PrepareChange();
			return ERROR_SUCCESS == nError;
		}
		bool IsChanged() const override { return !IsEqual(m_new, m_previous.values); }
		bool IsWaiting() const override { return m_bWasWaiting; }
		bool SaveBackup() override
		{
			if (!m_bHasBackup)
			{
				m_bNewBackup = m_store.Save(m_strInstanceId, m_previous);
				return m_bNewBackup;
			}
			return true;
		}
		void DropNewBackup() override
		{
			if (m_bNewBackup)
			{
				m_store.Remove(m_strInstanceId);
				m_bNewBackup = false;
			}
		}
		bool Write(LSTATUS& nError) override
		{
			nError = WriteConfigValues(m_strInstanceId, m_new, m_pfnOpen);
			return ERROR_SUCCESS == nError;
		}
		bool WritePrevious(LSTATUS& nError) override
		{
			nError = WriteConfigValues(m_strInstanceId, m_previous.values, m_pfnOpen);
			return ERROR_SUCCESS == nError;
		}
		bool WriteAfterFailedStart(LSTATUS& nError) override
		{
			if (!m_bWasWaiting)
			{
				return SettingsPart::WriteAfterFailedStart(nError);
			}
			nError = WriteConfigValues(m_strInstanceId, m_original, m_pfnOpen);
			return ERROR_SUCCESS == nError;
		}
		void MarkWaiting() override { m_store.SetWaiting(m_strInstanceId, true); }
		void Finish(InterruptAffinityPolicy::ApplyStatus status) override
		{
			using namespace InterruptAffinityPolicy;
			if (AppliedRestarted == status || AppliedRolledBack == status)
			{
				m_store.SetWaiting(m_strInstanceId, false);
			}
			else if (AppliedRebootRequired == status && IsChanged())
			{
				m_store.SetWaiting(m_strInstanceId, true);
			}
			if (IsOriginalInPlace(status, m_bRestore || IsEqual(m_new, m_original), m_bWasWaiting || IsEqual(m_previous.values, m_original)))
			{
				m_store.Remove(m_strInstanceId);
			}
		}
		void GetQueues(ApplyOutcome& outcome) const
		{
			outcome.queues = m_queues;
			outcome.nQueues = m_previous.parameters[ConfigQueues].nDefault;
		}
	};

	// Changes an adapter's RSS settings, and its interrupt settings if pInterrupts is given, with one restart. Checks the values
	// against the driver's description but not the CPU range: call CheckRange first. bRestart as for InterruptAffinityPolicy::Apply;
	// pfnRestart and pfnOpen: tests pass their own.
	inline ApplyOutcome Apply(InterruptAffinityPolicy::BackupStore& interruptStore, ConfigBackupStore& store, const std::wstring& strInstanceId,
		const InterruptAffinityPolicy::Settings* pInterrupts, const ConfigChange& change, bool bRestart,
		InterruptAffinityPolicy::RestartFunction pfnRestart = InterruptAffinityPolicy::RestartAndWait, OpenConfigKeyFunction pfnOpen = OpenConfigKey)
	{
		InterruptAffinityPolicy::InterruptPart interrupts(interruptStore, strInstanceId, pInterrupts);
		ConfigPart config(store, strInstanceId, &change, pfnOpen);
		std::vector<InterruptAffinityPolicy::SettingsPart*> vParts = { &config };
		if (pInterrupts)
		{
			vParts.push_back(&interrupts);
		}
		ApplyOutcome outcome;
		static_cast<InterruptAffinityPolicy::ApplyOutcome&>(outcome) = InterruptAffinityPolicy::ApplyParts(vParts, strInstanceId, bRestart, pfnRestart);
		return outcome;
	}

	// restores whatever was changed on a device, interrupt settings, RSS settings or both, with one restart
	inline ApplyOutcome Restore(InterruptAffinityPolicy::BackupStore& interruptStore, ConfigBackupStore& store, const std::wstring& strInstanceId, bool bRestart,
		InterruptAffinityPolicy::RestartFunction pfnRestart = InterruptAffinityPolicy::RestartAndWait, OpenConfigKeyFunction pfnOpen = OpenConfigKey)
	{
		InterruptAffinityPolicy::InterruptPart interrupts(interruptStore, strInstanceId, nullptr);
		ConfigPart config(store, strInstanceId, nullptr, pfnOpen);
		std::vector<InterruptAffinityPolicy::SettingsPart*> vParts;
		// RSS first: for a device that is gone each part drops its backup, and only the interrupt part reports an error
		if (store.Has(strInstanceId))
		{
			vParts.push_back(&config);
		}
		if (interruptStore.Has(strInstanceId))
		{
			vParts.push_back(&interrupts);
		}
		ApplyOutcome outcome;
		if (vParts.empty())
		{
			outcome.nError = ERROR_NOT_FOUND;
			return outcome;
		}
		static_cast<InterruptAffinityPolicy::ApplyOutcome&>(outcome) = InterruptAffinityPolicy::ApplyParts(vParts, strInstanceId, bRestart, pfnRestart);
		if (InterruptAffinityPolicy::ApplyFailed != outcome.status)
		{
			config.GetQueues(outcome);
		}
		return outcome;
	}

	// every device with a backup in either store
	inline std::vector<std::wstring> ListChanged(const InterruptAffinityPolicy::BackupStore& interruptStore, const ConfigBackupStore& store)
	{
		std::vector<std::wstring> vInstanceIds = interruptStore.List();
		for (const auto& strInstanceId : store.List())
		{
			if (std::none_of(vInstanceIds.begin(), vInstanceIds.end(), [&strInstanceId](const std::wstring& str) { return 0 == _wcsicmp(str.c_str(), strInstanceId.c_str()); }))
			{
				vInstanceIds.push_back(strInstanceId);
			}
		}
		return vInstanceIds;
	}

	// As InterruptAffinityPolicy::RestoreAll, for both kinds of settings. Each kind on its own, as nothing restarts here: for an
	// uninstall this is the last chance, so one that can't be restored must not hold up the other.
	inline bool RestoreAll(InterruptAffinityPolicy::BackupStore& interruptStore, ConfigBackupStore& store, std::vector<std::wstring>* pvFailed = nullptr,
		OpenConfigKeyFunction pfnOpen = OpenConfigKey)
	{
		std::vector<std::wstring> vFailed;
		bool bChanged = InterruptAffinityPolicy::RestoreAll(interruptStore, &vFailed);
		for (const auto& strInstanceId : store.List())
		{
			ConfigPart config(store, strInstanceId, nullptr, pfnOpen);
			const InterruptAffinityPolicy::ApplyOutcome outcome = InterruptAffinityPolicy::ApplyParts({ &config }, strInstanceId, false);
			if (InterruptAffinityPolicy::AppliedRebootRequired == outcome.status)
			{
				bChanged = true;
			}
			else if (InterruptAffinityPolicy::ApplyFailed == outcome.status
				&& std::none_of(vFailed.begin(), vFailed.end(), [&strInstanceId](const std::wstring& str) { return 0 == _wcsicmp(str.c_str(), strInstanceId.c_str()); }))
			{
				vFailed.push_back(strInstanceId);
			}
		}
		if (pvFailed)
		{
			pvFailed->insert(pvFailed->end(), vFailed.begin(), vFailed.end());
		}
		return bChanged;
	}
}
