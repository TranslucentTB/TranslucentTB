#pragma once
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <string_view>
#include <unordered_set>
#include <xamlOM.h>
#include "winrt.hpp"
#include "undefgetcurrenttime.h"
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.Xaml.h>
#include "redefgetcurrenttime.h"

#include "taskbarappearanceservice.hpp"

struct VisualTreeWatcher : winrt::implements<VisualTreeWatcher, IVisualTreeServiceCallback2, winrt::non_agile>
{
public:
	VisualTreeWatcher(winrt::com_ptr<IUnknown> site, wil::unique_event_nothrow&& readyEvent);

	VisualTreeWatcher(const VisualTreeWatcher&) = delete;
	VisualTreeWatcher& operator=(const VisualTreeWatcher&) = delete;

	VisualTreeWatcher(VisualTreeWatcher&&) = delete;
	VisualTreeWatcher& operator=(VisualTreeWatcher&&) = delete;

	// Re-advise visual tree changes until all taskbars are registered. Call on XAML UI thread only.
	void RequestRescan();

private:
	HRESULT STDMETHODCALLTYPE OnVisualTreeChange(ParentChildRelation relation, VisualElement element, VisualMutationType mutationType) override;
	HRESULT STDMETHODCALLTYPE OnElementStateChanged(InstanceHandle element, VisualElementState elementState, LPCWSTR context) noexcept override;

	wux::FrameworkElement FindParent(std::wstring_view name, wux::FrameworkElement element);

	void WatchThread();
	void OnIdleTimerTick();

	template<typename T>
	T FromHandle(InstanceHandle handle)
	{
		wf::IInspectable obj;
		winrt::check_hresult(m_XamlDiagnostics->GetIInspectableFromHandle(handle, reinterpret_cast<::IInspectable**>(winrt::put_abi(obj))));

		return obj.as<T>();
	}

	winrt::com_ptr<IXamlDiagnostics> m_XamlDiagnostics;
	winrt::com_ptr<TaskbarAppearanceService> m_AppearanceService;
	std::unordered_set<InstanceHandle> m_NonMatchingXamlSources;
	wil::unique_event_nothrow m_ReadyEvent; // keep a hold of the event so it stays set

	// Unadvise visual tree changes once taskbars are found to avoid Windows XAML Diagnostics
	// side effects (composition object leaks and virtual desktop taskbar icon rendering glitches).
	winrt::Windows::System::DispatcherQueueTimer m_IdleTimer;
	std::mutex m_WatchLock;
	std::condition_variable m_WatchChanged;
	bool m_WantWatching = true;
	std::atomic<bool> m_Watching = false;
};
