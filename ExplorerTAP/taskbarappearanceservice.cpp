#include "taskbarappearanceservice.hpp"
#include <algorithm>
#include <CommCtrl.h>
#include <RpcProxy.h>
#include <shellapi.h>
#include <wil/cppwinrt_helpers.h>
#include <winrt/Windows.Management.Deployment.h>

#include "constants.hpp"
#include "util/color.hpp"

#include "XamlBlurBrush.h"

extern "C"
{
	_Check_return_ HRESULT STDAPICALLTYPE DLLGETCLASSOBJECT_ENTRY(_In_ REFCLSID rclsid, _In_ REFIID riid, _Outptr_ void** ppv);
}

DWORD TaskbarAppearanceService::s_ProxyStubRegistrationCookie = 0;

namespace
{
	constexpr ULONGLONG MIN_RESCAN_BACKOFF = 5'000;
	constexpr ULONGLONG MAX_RESCAN_BACKOFF = 300'000;

	bool IsDetached(const wux::Shapes::Shape &control) noexcept
	{
		try
		{
			return control && !wux::Media::VisualTreeHelper::GetParent(control);
		}
		catch (...)
		{
			return true;
		}
	}
}

TaskbarAppearanceService::TaskbarAppearanceService() :
	m_RegisterCookie(0),
	m_XamlThreadQueue(winrt::Windows::System::DispatcherQueue::GetForCurrentThread()),
	m_RescanBackoff(MIN_RESCAN_BACKOFF)
{
	InstallProxyStub();
	winrt::check_hresult(RegisterActiveObject(static_cast<ITaskbarAppearanceService*>(this), CLSID_TaskbarAppearanceService, ACTIVEOBJECT_STRONG, &m_RegisterCookie));
}

HRESULT TaskbarAppearanceService::GetVersion(DWORD* apiVersion) noexcept
{
	if (apiVersion)
	{
		*apiVersion = TAP_API_VERSION;
	}

	return S_OK;
}

HRESULT TaskbarAppearanceService::SetTaskbarAppearance(HWND taskbar, TaskbarBrush brush, UINT color) try
{
	if (const auto info = GetTaskbarInfo(taskbar))
	{
		if (info->background.control && info->background.originalFill)
		{
			EnsureSubclass(taskbar);

			const winrt::Windows::UI::Color tint = Util::Color::FromABGR(color);
			wux::Media::Brush newBrush = nullptr;
			if (brush == Acrylic)
			{
				wux::Media::AcrylicBrush acrylicBrush;
				// on the taskbar, using Backdrop instead of HostBackdrop
				// makes the effect still show what's behind, but also not disable itself
				// when the window isn't active
				// this is because it sources what's behind the XAML, and the taskbar window
				// is transparent so what's behind is actually the content behind the window
				// (it doesn't need to poke a hole like HostBackdrop)
				acrylicBrush.BackgroundSource(wux::Media::AcrylicBackgroundSource::Backdrop);
				acrylicBrush.TintColor(tint);

				newBrush = std::move(acrylicBrush);
			}
			else if (brush == SolidColor)
			{
				wux::Media::SolidColorBrush solidBrush;
				solidBrush.Color(tint);

				newBrush = std::move(solidBrush);
			}

			info->background.control.Fill(newBrush);
		}
	}

	return S_OK;
}
catch (...)
{
	return winrt::to_hresult();
}

HRESULT TaskbarAppearanceService::SetTaskbarBlur(HWND taskbar, UINT color, FLOAT blurAmount) try
{
	if (const auto info = GetTaskbarInfo(taskbar))
	{
		if (info->background.control && info->background.originalFill)
		{
			EnsureSubclass(taskbar);

			const winrt::Windows::UI::Color tint = Util::Color::FromABGR(color);
			const wfn::float4 tintHdr = {
				tint.R / 255.0f,
				tint.G / 255.0f,
				tint.B / 255.0f,
				tint.A / 255.0f
			};

			auto compositor = wuxh::ElementCompositionPreview::GetElementVisual(info->background.control).Compositor();
			info->background.control.Fill(winrt::make<XamlBlurBrush>(std::move(compositor), blurAmount, tintHdr));
		}
	}

	return S_OK;
}
catch (...)
{
	return winrt::to_hresult();
}

HRESULT TaskbarAppearanceService::ReturnTaskbarToDefaultAppearance(HWND taskbar) try
{
	if (const auto info = GetTaskbarInfo(taskbar))
	{
		RestoreDefaultControlFill(info->background);
	}

	return S_OK;
}
catch (...)
{
	return winrt::to_hresult();
}

HRESULT TaskbarAppearanceService::SetTaskbarBorderVisibility(HWND taskbar, BOOL visible) try
{
	if (const auto info = GetTaskbarInfo(taskbar))
	{
		if (visible)
		{
			RestoreDefaultControlFill(info->border);
		}
		else if (info->border.control && info->border.originalFill)
		{
			wux::Media::SolidColorBrush brush;
			brush.Opacity(0);
			info->border.control.Fill(brush);
		}
	}

	return S_OK;
}
catch (...)
{
	return winrt::to_hresult();
}

HRESULT TaskbarAppearanceService::RestoreAllTaskbarsToDefault() try
{
	for (const auto& [handle, info] : m_Taskbars)
	{
		RestoreDefaultControlFill(info.background);
		RestoreDefaultControlFill(info.border);
	}

	return S_OK;
}
catch (...)
{
	return winrt::to_hresult();
}

HRESULT TaskbarAppearanceService::RestoreAllTaskbarsToDefaultWhenProcessDies(DWORD pid)
{
	if (!m_Process)
	{
		m_Process.reset(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, false, pid));
		if (!m_Process) [[unlikely]]
		{
			return HRESULT_FROM_WIN32(GetLastError());
		}

		if (!RegisterWaitForSingleObject(m_WaitHandle.put(), m_Process.get(), ProcessWaitCallback, this, INFINITE, WT_EXECUTEONLYONCE))
		{
			m_Process.reset();
			return HRESULT_FROM_WIN32(GetLastError());
		}

		return S_OK;
	}
	else
	{
		if (GetProcessId(m_Process.get()) == pid)
		{
			return S_OK; // already watching for this process to die.
		}
		else
		{
			return E_ILLEGAL_METHOD_CALL;
		}
	}
}

HRESULT TaskbarAppearanceService::KillExplorerWhenPackageUninstalls(LPCWSTR packageFullName) try
{
	const std::wstring_view packageFullNameSv { packageFullName };

	if (!m_PackageCatalog)
	{
		winrt::Windows::Management::Deployment::PackageManager pm;
		auto catalog = wam::PackageCatalog::OpenForPackage(pm.FindPackageForUser(L"", packageFullNameSv));

		m_PackageUninstallingToken = catalog.PackageUninstalling({ get_weak(), &TaskbarAppearanceService::OnPackageUninstalling });
		m_PackageUpdatingToken = catalog.PackageUpdating({ get_weak(), &TaskbarAppearanceService::OnPackageUpdating });
		m_PackageBeingWatched = packageFullNameSv;
		m_PackageCatalog = std::move(catalog);

		return S_OK;
	}
	else
	{
		if (m_PackageBeingWatched == packageFullNameSv)
		{
			return S_OK; // already watching for this package to get uninstalled.
		}
		else
		{
			return E_ILLEGAL_METHOD_CALL;
		}
	}
}
catch (...)
{
	return winrt::to_hresult();
}

void TaskbarAppearanceService::RegisterTaskbar(InstanceHandle frameHandle, HWND window)
{
	// Keep previously saved state (especially originalFill) on visual tree rescans.
	if (const auto it = m_Taskbars.find(frameHandle); it != m_Taskbars.end())
	{
		if (it->second.window == window)
		{
			return;
		}

		UntrackControl(it->second.background);
		UntrackControl(it->second.border);
		m_Taskbars.erase(it);
	}

	TaskbarInfo info { { }, { }, window };
	for (auto it = m_Taskbars.begin(); it != m_Taskbars.end(); ++it)
	{
		if (it->second.window == window)
		{
			info = std::move(it->second);
			m_Taskbars.erase(it);
			break;
		}
	}

	m_Taskbars.insert_or_assign(frameHandle, std::move(info));
}

void TaskbarAppearanceService::RegisterTaskbarBackground(InstanceHandle frameHandle, wux::Shapes::Shape element)
{
	if (const auto it = m_Taskbars.find(frameHandle); it != m_Taskbars.end())
	{
		// sometimes we may see objects come with their fill set to null, wait until the system initialized it before
		// we start messing with it
		// in the future if the taskbar doesn't change the original brush's color, but tries to swap the entire brush
		// this could be useful to suppress it and update the saved brush
		TrackControl(it->second.background, element, &TaskbarAppearanceService::OnTaskbarBackgroundUpdated);
	}
}

void TaskbarAppearanceService::RegisterTaskbarBorder(InstanceHandle frameHandle, wux::Shapes::Shape element)
{
	if (const auto it = m_Taskbars.find(frameHandle); it != m_Taskbars.end())
	{
		TrackControl(it->second.border, element, &TaskbarAppearanceService::OnTaskbarBorderUpdated);
	}
}

void TaskbarAppearanceService::UnregisterTaskbar(InstanceHandle frameHandle)
{
	if (auto it = m_Taskbars.find(frameHandle); it != m_Taskbars.end())
	{
		UntrackControl(it->second.background);
		UntrackControl(it->second.border);

		m_Taskbars.erase(it);
	}
}

bool TaskbarAppearanceService::HasCompleteTaskbars()
{
	PruneTaskbars();

	return !m_Taskbars.empty() && std::ranges::all_of(m_Taskbars, [](const auto &taskbar)
	{
		return taskbar.second.background.control && taskbar.second.border.control;
	});
}

void TaskbarAppearanceService::SetRescanRequester(std::function<void()> requester)
{
	m_RescanRequester = std::move(requester);
}

void TaskbarAppearanceService::TrackControl(ControlInfo<wux::Shapes::Shape> &info, const wux::Shapes::Shape &element, FillChangedHandler handler)
{
	if (info.control == element)
	{
		return;
	}

	UntrackControl(info);

	info.control = element;
	info.fillChangedToken = element.RegisterPropertyChangedCallback(wux::Shapes::Shape::FillProperty(), { get_weak(), FillChangedHandler { handler } });
	info.originalFill = element.Fill();
}

void TaskbarAppearanceService::UntrackControl(ControlInfo<wux::Shapes::Shape> &info) noexcept
{
	if (info.control && info.fillChangedToken != 0)
	{
		try
		{
			info.control.UnregisterPropertyChangedCallback(wux::Shapes::Shape::FillProperty(), info.fillChangedToken);
		}
		catch (...)
		{
		}
	}

	info = { };
}

void TaskbarAppearanceService::PruneTaskbars()
{
	std::erase_if(m_Taskbars, [](auto &taskbar)
	{
		if (!IsWindow(taskbar.second.window))
		{
			UntrackControl(taskbar.second.background);
			UntrackControl(taskbar.second.border);
			return true;
		}
		else
		{
			return false;
		}
	});
}

void TaskbarAppearanceService::RequestRescan() noexcept
{
	if (m_RescanRequester)
	{
		const ULONGLONG now = GetTickCount64();
		if (now >= m_NextRescanTick)
		{
			m_NextRescanTick = now + m_RescanBackoff;
			m_RescanBackoff = (std::min)(m_RescanBackoff * 2, MAX_RESCAN_BACKOFF);

			try
			{
				m_RescanRequester();
			}
			catch (...)
			{
			}
		}
	}
}

TaskbarAppearanceService::~TaskbarAppearanceService()
{
	if (m_PackageCatalog)
	{
		m_PackageCatalog.PackageUpdating(m_PackageUpdatingToken);
		m_PackageCatalog.PackageUninstalling(m_PackageUninstallingToken);

		m_PackageBeingWatched.clear();
		m_PackageUpdatingToken = { };
		m_PackageUninstallingToken = { };
		m_PackageCatalog = nullptr;
	}

	// wait for all callbacks to be done, as they have a raw pointer to the instance.
	winrt::check_bool(UnregisterWaitEx(m_WaitHandle.get(), INVALID_HANDLE_VALUE));
	m_WaitHandle.release();

	m_Process.reset();

	winrt::check_hresult(RestoreAllTaskbarsToDefault());
	winrt::check_hresult(RevokeActiveObject(m_RegisterCookie, nullptr));
}

void TaskbarAppearanceService::InstallProxyStub()
{
	if (!s_ProxyStubRegistrationCookie)
	{
		winrt::com_ptr<IUnknown> proxyStub;
		winrt::check_hresult(DLLGETCLASSOBJECT_ENTRY(PROXY_CLSID_IS, winrt::guid_of<decltype(proxyStub)::type>(), proxyStub.put_void()));
		winrt::check_hresult(CoRegisterClassObject(PROXY_CLSID_IS, proxyStub.get(), CLSCTX_INPROC_SERVER, REGCLS_MULTIPLEUSE, &s_ProxyStubRegistrationCookie));

		winrt::check_hresult(CoRegisterPSClsid(IID_ITaskbarAppearanceService, PROXY_CLSID_IS));
		winrt::check_hresult(CoRegisterPSClsid(IID_IVersionedApi, PROXY_CLSID_IS));
	}
}

void TaskbarAppearanceService::UninstallProxyStub()
{
	if (s_ProxyStubRegistrationCookie)
	{
		winrt::check_hresult(CoRevokeClassObject(s_ProxyStubRegistrationCookie));
	}
}

winrt::fire_and_forget TaskbarAppearanceService::OnProcessDied()
{
	m_WaitHandle.reset();
	m_Process.reset();

	const auto self_weak = get_weak();
	co_await wil::resume_foreground(m_XamlThreadQueue);

	if (const auto self = self_weak.get())
	{
		self->RestoreAllTaskbarsToDefault();
	}
}

void TaskbarAppearanceService::OnPackageUninstalling(const wam::PackageCatalog&, const wam::PackageUninstallingEventArgs &args)
{
	if (args.Package().Id().FullName() == m_PackageBeingWatched)
	{
		// kill explorer to force the system to restart it, thereby unloading our DLL.
		TerminateProcess(GetCurrentProcess(), 0);
	}
}

void TaskbarAppearanceService::OnPackageUpdating(const wam::PackageCatalog&, const wam::PackageUpdatingEventArgs &args)
{
	if (args.SourcePackage().Id().FullName() == m_PackageBeingWatched)
	{
		// kill explorer to force the system to restart it, thereby unloading our DLL.
		TerminateProcess(GetCurrentProcess(), 0);
	}
}

std::optional<TaskbarAppearanceService::TaskbarInfo> TaskbarAppearanceService::GetTaskbarInfo(HWND taskbar) noexcept
{
	for (const auto& [handle, info] : m_Taskbars)
	{
		if (GetAncestor(info.window, GA_PARENT) == taskbar)
		{
			if (IsDetached(info.background.control) || IsDetached(info.border.control))
			{
				RequestRescan();
			}
			else
			{
				m_RescanBackoff = MIN_RESCAN_BACKOFF;
			}

			return info;
		}
	}

	RequestRescan();
	return std::nullopt;
}

void TaskbarAppearanceService::OnTaskbarBackgroundUpdated(const wux::DependencyObject &sender, const wux::DependencyProperty&)
{
	for (auto& [handle, info] : m_Taskbars)
	{
		if (sender == info.background.control && !info.background.originalFill)
		{
			info.background.originalFill = info.background.control.Fill();
		}
	}
}

void TaskbarAppearanceService::OnTaskbarBorderUpdated(const wux::DependencyObject &sender, const wux::DependencyProperty&)
{
	for (auto& [handle, info] : m_Taskbars)
	{
		if (sender == info.border.control && !info.border.originalFill)
		{
			info.border.originalFill = info.border.control.Fill();
		}
	}
}

void TaskbarAppearanceService::RestoreDefaultControlFill(const ControlInfo<wux::Shapes::Shape> &info)
{
	if (info.control && info.originalFill)
	{
		info.control.Fill(info.originalFill);
	}
}

void TaskbarAppearanceService::ProcessWaitCallback(void* parameter, BOOLEAN)
{
	static_cast<TaskbarAppearanceService *>(parameter)->OnProcessDied();
}

void TaskbarAppearanceService::EnsureSubclass(HWND taskbar)
{
	if (!m_SubclassedWindows.contains(taskbar))
	{
		if (SetWindowSubclass(taskbar, TaskbarSubclassProc, reinterpret_cast<UINT_PTR>(taskbar), reinterpret_cast<DWORD_PTR>(this)))
		{
			m_SubclassedWindows.insert(taskbar);
		}
	}
}

LRESULT TaskbarAppearanceService::TaskbarSubclassProc(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam, UINT_PTR, DWORD_PTR dwRefData)
{
	switch (uMsg)
	{
	case WM_PAINT:
	{
		RECT rect;
		if (GetClientRect(hWnd, &rect))
		{
			if (wil::unique_hdc_window dc { wil::window_dc(GetDCEx(hWnd, nullptr, DCX_WINDOW | DCX_CACHE), hWnd) })
			{
				FillRect(dc.get(), &rect, reinterpret_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
			}
		}

		break;
	}

	case WM_NCDESTROY:
		reinterpret_cast<TaskbarAppearanceService*>(dwRefData)->m_SubclassedWindows.erase(hWnd);
		break;
	}

	return DefSubclassProc(hWnd, uMsg, wParam, lParam);
}
