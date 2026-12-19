#include "visualtreewatcher.hpp"
#include <chrono>
#include <thread>
#include <windows.ui.xaml.hosting.desktopwindowxamlsource.h>
#include "undefgetcurrenttime.h"
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.UI.Xaml.Hosting.h>
#include "redefgetcurrenttime.h"

namespace
{
	constexpr std::chrono::seconds WATCH_IDLE_DELAY { 3 };
}

VisualTreeWatcher::VisualTreeWatcher(winrt::com_ptr<IUnknown> site, wil::unique_event_nothrow&& readyEvent) :
	m_XamlDiagnostics(site.as<IXamlDiagnostics>()),
	m_AppearanceService(winrt::make_self<TaskbarAppearanceService>()),
	m_ReadyEvent(std::move(readyEvent)),
	m_IdleTimer(winrt::Windows::System::DispatcherQueue::GetForCurrentThread().CreateTimer())
{
	m_IdleTimer.Interval(WATCH_IDLE_DELAY);
	m_IdleTimer.IsRepeating(false);
	m_IdleTimer.Tick([this](const winrt::Windows::System::DispatcherQueueTimer&, const wf::IInspectable&)
	{
		OnIdleTimerTick();
	});
	m_IdleTimer.Start();

	m_AppearanceService->SetRescanRequester([this]
	{
		RequestRescan();
	});

	// Calling AdviseVisualTreeChange from a separate thread solves some hangs.
	std::thread([self_strong = get_strong()]
	{
		self_strong->WatchThread();
	}).detach();
}

void VisualTreeWatcher::RequestRescan()
{
	{
		std::scoped_lock guard(m_WatchLock);
		m_WantWatching = true;
	}

	m_WatchChanged.notify_one();
	m_IdleTimer.Start();
}

void VisualTreeWatcher::WatchThread()
{
	const auto treeService = m_XamlDiagnostics.as<IVisualTreeService3>();

	bool watching = false;
	bool firstAdvise = true;
	while (true)
	{
		bool wantWatching;
		{
			std::unique_lock guard(m_WatchLock);
			m_WatchChanged.wait(guard, [this, watching] { return m_WantWatching != watching; });
			wantWatching = m_WantWatching;
		}

		if (wantWatching)
		{
			// AdviseVisualTreeChange is special-cased to bring us to the UI thread for the callback.
			const HRESULT hr = treeService->AdviseVisualTreeChange(this);
			if (firstAdvise)
			{
				firstAdvise = false;
				winrt::check_hresult(hr);
				m_ReadyEvent.SetEvent();
			}

			if (SUCCEEDED(hr))
			{
				watching = true;
				m_Watching = true;
			}
			else
			{
				std::scoped_lock guard(m_WatchLock);
				m_WantWatching = false;
			}
		}
		else
		{
			m_Watching = false;
			treeService->UnadviseVisualTreeChange(this);
			watching = false;
		}
	}
}

void VisualTreeWatcher::OnIdleTimerTick()
{
	const bool complete = m_Watching && m_AppearanceService->HasCompleteTaskbars();

	bool keepWaiting;
	{
		std::scoped_lock guard(m_WatchLock);
		if (m_WantWatching && complete)
		{
			m_WantWatching = false;
		}

		keepWaiting = m_WantWatching;
	}

	if (keepWaiting)
	{
		m_IdleTimer.Start();
	}
	else
	{
		m_WatchChanged.notify_one();
	}
}

HRESULT VisualTreeWatcher::OnVisualTreeChange(ParentChildRelation relation, VisualElement element, VisualMutationType mutationType) try
{
	// ownership of these strings is given to us lol
	wil::unique_bstr filename(element.SrcInfo.FileName);
	wil::unique_bstr hash(element.SrcInfo.Hash);
	wil::unique_bstr name(element.Name);
	wil::unique_bstr type(element.Type);

	switch (mutationType)
	{
	case Add:
	{
		const std::wstring_view type_view { type.get(), SysStringLen(type.get())};
		if (type_view == winrt::name_of<wuxh::DesktopWindowXamlSource>())
		{
			// we cannot check if the source contains a taskbar here,
			// because when a new taskbar gets added the source gets created
			// without containing anything initially. save the source to a set
			// of handles so we can later match it against the added TaskbarFrame.
			m_NonMatchingXamlSources.insert(element.Handle);
			m_IdleTimer.Start();
		}
		else if (type_view == L"Taskbar.TaskbarFrame")
		{
			// we found a taskbar. match it up to the xaml source.
			const auto rootContent = FromHandle<wux::UIElement>(element.Handle).XamlRoot().Content();

			for (auto it = m_NonMatchingXamlSources.begin(); it != m_NonMatchingXamlSources.end(); )
			{
				wuxh::DesktopWindowXamlSource xamlSource = nullptr;
				wux::UIElement content = nullptr;
				try
				{
					xamlSource = FromHandle<wuxh::DesktopWindowXamlSource>(*it);
					content = xamlSource.Content();
				}
				catch (const winrt::hresult_wrong_thread&)
				{
					++it;
					continue;
				}
				catch (const winrt::hresult_error&)
				{
					it = m_NonMatchingXamlSources.erase(it);
					continue;
				}

				if (content == rootContent)
				{
					const auto nativeSource = xamlSource.as<IDesktopWindowXamlSourceNative>();

					HWND hwnd = nullptr;
					winrt::check_hresult(nativeSource->get_WindowHandle(&hwnd));

					m_AppearanceService->RegisterTaskbar(element.Handle, hwnd);
					m_NonMatchingXamlSources.erase(it);

					break;
				}

				++it;
			}

			m_IdleTimer.Start();
		}
		else if (type_view == winrt::name_of<wux::Shapes::Rectangle>())
		{
			const std::wstring_view name_view { name.get(), SysStringLen(name.get())};
			const auto backgroundFill = name_view == L"BackgroundFill";
			const auto backgroundStroke = name_view == L"BackgroundStroke";
			if (backgroundFill || backgroundStroke)
			{
				if (const auto frame = FindParent(L"TaskbarFrame", FromHandle<wux::FrameworkElement>(relation.Parent)))
				{
					InstanceHandle handle = 0;
					winrt::check_hresult(m_XamlDiagnostics->GetHandleFromIInspectable(static_cast<::IInspectable*>(winrt::get_abi(frame)), &handle));

					const auto shape = FromHandle<wux::Shapes::Rectangle>(element.Handle);
					if (backgroundFill)
					{
						m_AppearanceService->RegisterTaskbarBackground(handle, shape);
					}
					else if (backgroundStroke)
					{
						m_AppearanceService->RegisterTaskbarBorder(handle, shape);
					}

					m_IdleTimer.Start();
				}
			}
		}

		break;
	}

	case Remove: // only element.Handle is valid
		m_AppearanceService->UnregisterTaskbar(element.Handle);
		m_NonMatchingXamlSources.erase(element.Handle);
		break;
	}

	return S_OK;
}
catch (...)
{
	return winrt::to_hresult();
}

HRESULT VisualTreeWatcher::OnElementStateChanged(InstanceHandle, VisualElementState, LPCWSTR) noexcept
{
	return S_OK;
}

wux::FrameworkElement VisualTreeWatcher::FindParent(std::wstring_view name, wux::FrameworkElement element)
{
	const auto parent = wux::Media::VisualTreeHelper::GetParent(element).try_as<wux::FrameworkElement>();
	if (parent)
	{
		if (parent.Name() == name)
		{
			return parent;
		}
		else
		{
			return FindParent(name, parent);
		}
	}
	else
	{
		return nullptr;
	}
}
