#include "pch.h"
#include "AudioPlaybackConnector.h"

LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
void SetupFlyout();
void SetupMenu();
winrt::fire_and_forget ConnectDevice(DevicePicker, std::wstring_view);
void SetupDevicePicker();
void SetupSvgIcon();
void UpdateNotifyIcon();

namespace
{
	// Only used after a connection was actually closed, so a new open does not start
	// while Windows is still releasing the previous one. A first connect does not wait.
	constexpr auto kReconnectCooldown = std::chrono::milliseconds(1500);
	constexpr int kMaxAttempts = 3;

	struct UiAffinity
	{
		winrt::apartment_context context;
		winrt::Windows::System::DispatcherQueue queue{ nullptr };
	};

	UiAffinity CaptureUi()
	{
		UiAffinity ui;
		ui.queue = winrt::Windows::System::DispatcherQueue::GetForCurrentThread();
		return ui;
	}

	// resume_after (and any other thread-pool continuation) must come back to the UI
	// thread before touching the picker, the connection table, or XAML.
	winrt::Windows::Foundation::IAsyncAction ResumeOnUi(UiAffinity ui)
	{
		if (ui.queue)
		{
			if (co_await winrt::resume_foreground(ui.queue))
				co_return;
		}
		co_await ui.context;
	}

	winrt::Windows::Foundation::IAsyncAction DelayOnUi(UiAffinity ui, std::chrono::milliseconds delay)
	{
		if (delay.count() > 0)
			co_await winrt::resume_after(delay);
		co_await ResumeOnUi(ui);
	}

	bool g_shuttingDown = false;
	uint64_t g_nextGeneration = 0;
	std::unordered_map<std::wstring, std::chrono::steady_clock::time_point> g_lastCloseTime;
	std::unordered_map<std::wstring, uint64_t> g_connectGeneration;
	std::unordered_set<std::wstring> g_connecting;
	std::unordered_map<std::wstring, std::wstring> g_deviceErrors;

	bool IsCurrentAttempt(std::wstring const& deviceId, uint64_t generation)
	{
		auto it = g_connectGeneration.find(deviceId);
		return it != g_connectGeneration.end() && it->second == generation;
	}

	bool IsCurrentConnection(std::wstring const& deviceId, AudioPlaybackConnection const& connection)
	{
		auto it = g_audioPlaybackConnections.find(deviceId);
		return it != g_audioPlaybackConnections.end() && it->second.second == connection;
	}

	void MarkDeviceClosed(std::wstring const& deviceId)
	{
		g_lastCloseTime.insert_or_assign(deviceId, std::chrono::steady_clock::now());
	}

	std::chrono::milliseconds CooldownRemaining(std::wstring const& deviceId)
	{
		auto lastClose = g_lastCloseTime.find(deviceId);
		if (lastClose == g_lastCloseTime.end())
			return std::chrono::milliseconds::zero();

		auto elapsed = std::chrono::steady_clock::now() - lastClose->second;
		if (elapsed >= kReconnectCooldown)
			return std::chrono::milliseconds::zero();

		return std::chrono::duration_cast<std::chrono::milliseconds>(kReconnectCooldown - elapsed);
	}

	// Erase before Close(). A Closed notification can run inline, and looking the
	// connection up by device id alone would let that old notification delete a new one.
	void ReleaseTrackedConnection(std::wstring const& deviceId)
	{
		auto it = g_audioPlaybackConnections.find(deviceId);
		if (it == g_audioPlaybackConnections.end())
			return;

		auto connection = it->second.second;
		g_audioPlaybackConnections.erase(it);
		MarkDeviceClosed(deviceId);
		try
		{
			connection.Close();
		}
		catch (winrt::hresult_error const&)
		{
			LOG_CAUGHT_EXCEPTION();
		}
	}

	uint64_t BeginAttempt(std::wstring const& deviceId)
	{
		auto generation = ++g_nextGeneration;
		g_connectGeneration.insert_or_assign(deviceId, generation);
		g_connecting.insert(deviceId);
		g_deviceErrors.erase(deviceId);
		return generation;
	}

	void CancelAttempt(std::wstring const& deviceId)
	{
		g_connectGeneration.insert_or_assign(deviceId, ++g_nextGeneration);
		g_connecting.erase(deviceId);
		g_deviceErrors.erase(deviceId);
		ReleaseTrackedConnection(deviceId);
	}

	bool IsRetryableHresult(uint32_t hr)
	{
		switch (hr)
		{
		case 0x80070005: // E_ACCESSDENIED
		case 0x80070002: // ERROR_FILE_NOT_FOUND
		case 0x80070490: // ERROR_NOT_FOUND
			return false;
		default:
			return true;
		}
	}

	std::wstring FormatHresult(winrt::hresult_error const& ex)
	{
		std::wstring errorMessage(64, L'\0');
		while (true)
		{
			auto result = swprintf(errorMessage.data(), errorMessage.size(), L"%s (0x%08X)", ex.message().c_str(), static_cast<uint32_t>(ex.code()));
			if (result < 0)
				errorMessage.resize(errorMessage.size() * 2);
			else
			{
				errorMessage.resize(static_cast<size_t>(result));
				return errorMessage;
			}
		}
	}

	void OnConnectionStateChanged(std::wstring const& deviceId, uint64_t generation, AudioPlaybackConnection const& sender)
	{
		if (g_shuttingDown)
			return;
		if (sender.State() != AudioPlaybackConnectionState::Closed)
			return;
		// A late Closed event from a connection we already replaced must not drop the new one.
		if (!IsCurrentConnection(deviceId, sender))
			return;

		// StartAsync/OpenAsync are still running. Closing here disconnects the phone
		// while Windows is bringing the link up, and the next attempt does it again.
		if (g_connecting.find(deviceId) != g_connecting.end() && IsCurrentAttempt(deviceId, generation))
			return;

		auto it = g_audioPlaybackConnections.find(deviceId);
		if (it == g_audioPlaybackConnections.end())
			return;

		auto deviceInfo = it->second.first;
		g_audioPlaybackConnections.erase(it);
		MarkDeviceClosed(deviceId);

		if (g_devicePicker)
			g_devicePicker.SetDisplayStatus(deviceInfo, {}, DevicePickerDisplayStatusOptions::None);

		try
		{
			sender.Close();
		}
		catch (winrt::hresult_error const&)
		{
			LOG_CAUGHT_EXCEPTION();
		}
	}

	void WatchConnection(AudioPlaybackConnection const& connection, std::wstring const& deviceId, uint64_t generation, winrt::Windows::System::DispatcherQueue const& queue)
	{
		connection.StateChanged([deviceId, generation, queue](auto const& sender, auto const&) {
			auto apply = [=]()
			{
				OnConnectionStateChanged(deviceId, generation, sender);
			};

			try
			{
				if (queue && !queue.HasThreadAccess())
				{
					if (!queue.TryEnqueue([apply]() { apply(); }))
						apply();
					return;
				}
				apply();
			}
			catch (winrt::hresult_error const&)
			{
				LOG_CAUGHT_EXCEPTION();
			}
		});
	}

	winrt::fire_and_forget RefreshDeviceStatuses(DevicePicker picker)
	{
		auto ui = CaptureUi();
		try
		{
			auto devices = co_await DeviceInformation::FindAllAsync(AudioPlaybackConnection::GetDeviceSelector());
			co_await ResumeOnUi(ui);
			if (g_shuttingDown || !picker)
				co_return;

			for (auto const& device : devices)
			{
				auto const deviceId = std::wstring(device.Id());
				if (g_connecting.find(deviceId) != g_connecting.end())
					continue;

				auto connected = g_audioPlaybackConnections.find(deviceId);
				auto error = g_deviceErrors.find(deviceId);
				if (connected != g_audioPlaybackConnections.end())
					picker.SetDisplayStatus(device, _(L"Connected"), DevicePickerDisplayStatusOptions::ShowDisconnectButton);
				else if (error != g_deviceErrors.end())
					picker.SetDisplayStatus(device, error->second, DevicePickerDisplayStatusOptions::ShowRetryButton);
				else
					picker.SetDisplayStatus(device, {}, DevicePickerDisplayStatusOptions::None);
			}
		}
		catch (winrt::hresult_error const&)
		{
			LOG_CAUGHT_EXCEPTION();
		}
	}
}

int APIENTRY wWinMain(_In_ HINSTANCE hInstance,
	_In_opt_ HINSTANCE hPrevInstance,
	_In_ LPWSTR    lpCmdLine,
	_In_ int       nCmdShow)
{
	UNREFERENCED_PARAMETER(hPrevInstance);
	UNREFERENCED_PARAMETER(lpCmdLine);
	UNREFERENCED_PARAMETER(nCmdShow);

	g_hInst = hInstance;

	// XAML Islands and DevicePicker run on this thread. A single-threaded apartment
	// makes co_await of WinRT operations, and co_await of an apartment_context captured
	// here, resume on this same UI thread. resume_after itself always resumes on the
	// thread pool, so those waits hop back explicitly.
	winrt::init_apartment(winrt::apartment_type::single_threaded);

	bool supported = false;
	try
	{
		using namespace winrt::Windows::Foundation::Metadata;

		supported = ApiInformation::IsTypePresent(winrt::name_of<DesktopWindowXamlSource>()) &&
			ApiInformation::IsTypePresent(winrt::name_of<AudioPlaybackConnection>());
	}
	catch (winrt::hresult_error const&)
	{
		supported = false;
		LOG_CAUGHT_EXCEPTION();
	}
	if (!supported)
	{
		TaskDialog(nullptr, nullptr, _(L"Unsupported Operating System"), nullptr, _(L"AudioPlaybackConnector is not supported on this operating system version."), TDCBF_OK_BUTTON, TD_ERROR_ICON, nullptr);
		return EXIT_FAILURE;
	}

	WNDCLASSEXW wcex = {
		.cbSize = sizeof(wcex),
		.lpfnWndProc = WndProc,
		.hInstance = hInstance,
		.hIcon = LoadIconW(hInstance, MAKEINTRESOURCEW(IDI_AUDIOPLAYBACKCONNECTOR)),
		.hCursor = LoadCursorW(nullptr, IDC_ARROW),
		.lpszClassName = L"AudioPlaybackConnector",
		.hIconSm = wcex.hIcon
	};

	RegisterClassExW(&wcex);

	// When parent window size is 0x0 or invisible, the dpi scale of menu is incorrect. Here we set window size to 1x1 and use WS_EX_LAYERED to make window looks like invisible.
	g_hWnd = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TOPMOST, L"AudioPlaybackConnector", nullptr, WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, hInstance, nullptr);
	FAIL_FAST_LAST_ERROR_IF_NULL(g_hWnd);
	FAIL_FAST_IF_WIN32_BOOL_FALSE(SetLayeredWindowAttributes(g_hWnd, 0, 0, LWA_ALPHA));

	DesktopWindowXamlSource desktopSource;
	auto desktopSourceNative2 = desktopSource.as<IDesktopWindowXamlSourceNative2>();
	winrt::check_hresult(desktopSourceNative2->AttachToWindow(g_hWnd));
	winrt::check_hresult(desktopSourceNative2->get_WindowHandle(&g_hWndXaml));

	g_xamlCanvas = Canvas();
	desktopSource.Content(g_xamlCanvas);

	LoadSettings();
	SetupFlyout();
	SetupMenu();
	SetupDevicePicker();
	SetupSvgIcon();

	g_nid.hWnd = g_niid.hWnd = g_hWnd;
	wcscpy_s(g_nid.szTip, _(L"AudioPlaybackConnector"));
	UpdateNotifyIcon();

	WM_TASKBAR_CREATED = RegisterWindowMessageW(L"TaskbarCreated");
	LOG_LAST_ERROR_IF(WM_TASKBAR_CREATED == 0);

	PostMessageW(g_hWnd, WM_CONNECTDEVICE, 0, 0);

	MSG msg;
	while (GetMessageW(&msg, nullptr, 0, 0))
	{
		BOOL processed = FALSE;
		winrt::check_hresult(desktopSourceNative2->PreTranslateMessage(&msg, &processed));
		if (!processed)
		{
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
	}

	return static_cast<int>(msg.wParam);
}

LRESULT CALLBACK WndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam)
{
	switch (message)
	{
	case WM_DESTROY:
		g_shuttingDown = true;
		{
			// Copy first. Close() can raise StateChanged inline, and that must not
			// mutate the map while it is being walked or before settings are saved.
			std::vector<std::pair<DeviceInformation, AudioPlaybackConnection>> connections;
			connections.reserve(g_audioPlaybackConnections.size());
			for (const auto& connection : g_audioPlaybackConnections)
				connections.push_back(connection.second);
			for (const auto& connection : connections)
			{
				try
				{
					connection.second.Close();
				}
				catch (winrt::hresult_error const&)
				{
					LOG_CAUGHT_EXCEPTION();
				}
				g_devicePicker.SetDisplayStatus(connection.first, {}, DevicePickerDisplayStatusOptions::None);
			}
		}
		if (g_reconnect)
		{
			SaveSettings();
			g_audioPlaybackConnections.clear();
		}
		else
		{
			g_audioPlaybackConnections.clear();
			SaveSettings();
		}
		Shell_NotifyIconW(NIM_DELETE, &g_nid);
		PostQuitMessage(0);
		break;
	case WM_SETTINGCHANGE:
		if (lParam && CompareStringOrdinal(reinterpret_cast<LPCWCH>(lParam), -1, L"ImmersiveColorSet", -1, TRUE) == CSTR_EQUAL)
		{
			UpdateNotifyIcon();
		}
		break;
	case WM_NOTIFYICON:
		switch (LOWORD(lParam))
		{
		case NIN_SELECT:
		case NIN_KEYSELECT:
		{
			using namespace winrt::Windows::UI::Popups;

			RECT iconRect;
			auto hr = Shell_NotifyIconGetRect(&g_niid, &iconRect);
			if (FAILED(hr))
			{
				LOG_HR(hr);
				break;
			}

			auto dpi = GetDpiForWindow(hWnd);
			Rect rect = {
				static_cast<float>(iconRect.left * USER_DEFAULT_SCREEN_DPI / dpi),
				static_cast<float>(iconRect.top * USER_DEFAULT_SCREEN_DPI / dpi),
				static_cast<float>((iconRect.right - iconRect.left) * USER_DEFAULT_SCREEN_DPI / dpi),
				static_cast<float>((iconRect.bottom - iconRect.top) * USER_DEFAULT_SCREEN_DPI / dpi)
			};

			SetWindowPos(hWnd, HWND_TOPMOST, 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN), SWP_HIDEWINDOW);
			SetForegroundWindow(hWnd);
			RefreshDeviceStatuses(g_devicePicker);
			g_devicePicker.Show(rect, Placement::Above);
		}
		break;
		case WM_RBUTTONUP: // Menu activated by mouse click
			g_menuFocusState = FocusState::Pointer;
			break;
		case WM_CONTEXTMENU:
		{
			if (g_menuFocusState == FocusState::Unfocused)
				g_menuFocusState = FocusState::Keyboard;

			auto dpi = GetDpiForWindow(hWnd);
			Point point = {
				static_cast<float>(GET_X_LPARAM(wParam) * USER_DEFAULT_SCREEN_DPI / dpi),
				static_cast<float>(GET_Y_LPARAM(wParam) * USER_DEFAULT_SCREEN_DPI / dpi)
			};

			SetWindowPos(g_hWndXaml, 0, 0, 0, 0, 0, SWP_NOZORDER | SWP_SHOWWINDOW);
			SetWindowPos(g_hWnd, HWND_TOPMOST, 0, 0, 1, 1, SWP_SHOWWINDOW);
			SetForegroundWindow(hWnd);

			g_xamlMenu.ShowAt(g_xamlCanvas, point);
		}
		break;
		}
		break;
	case WM_CONNECTDEVICE:
		if (g_reconnect)
		{
			for (const auto& i : g_lastDevices)
			{
				ConnectDevice(g_devicePicker, i);
			}
			g_lastDevices.clear();
		}
		break;
	default:
		if (WM_TASKBAR_CREATED && message == WM_TASKBAR_CREATED)
		{
			UpdateNotifyIcon();
		}
		return DefWindowProcW(hWnd, message, wParam, lParam);
	}
	return 0;
}

void SetupFlyout()
{
	TextBlock textBlock;
	textBlock.Text(_(L"All connections will be closed.\nExit anyway?"));
	textBlock.Margin({ 0, 0, 0, 12 });

	static CheckBox checkbox;
	checkbox.IsChecked(g_reconnect);
	checkbox.Content(winrt::box_value(_(L"Reconnect on next start")));

	Button button;
	button.Content(winrt::box_value(_(L"Exit")));
	button.HorizontalAlignment(HorizontalAlignment::Right);
	button.Click([](const auto&, const auto&) {
		g_reconnect = checkbox.IsChecked().Value();
		PostMessageW(g_hWnd, WM_CLOSE, 0, 0);
	});

	StackPanel stackPanel;
	stackPanel.Children().Append(textBlock);
	stackPanel.Children().Append(checkbox);
	stackPanel.Children().Append(button);

	Flyout flyout;
	flyout.ShouldConstrainToRootBounds(false);
	flyout.Content(stackPanel);

	g_xamlFlyout = flyout;
}

void SetupMenu()
{
	// https://docs.microsoft.com/en-us/windows/uwp/design/style/segoe-ui-symbol-font
	FontIcon settingsIcon;
	settingsIcon.Glyph(L"\xE713");

	MenuFlyoutItem settingsItem;
	settingsItem.Text(_(L"Bluetooth Settings"));
	settingsItem.Icon(settingsIcon);
	settingsItem.Click([](const auto&, const auto&) {
		winrt::Windows::System::Launcher::LaunchUriAsync(Uri(L"ms-settings:bluetooth"));
	});

	FontIcon closeIcon;
	closeIcon.Glyph(L"\xE8BB");

	MenuFlyoutItem exitItem;
	exitItem.Text(_(L"Exit"));
	exitItem.Icon(closeIcon);
	exitItem.Click([](const auto&, const auto&) {
		if (g_audioPlaybackConnections.size() == 0)
		{
			PostMessageW(g_hWnd, WM_CLOSE, 0, 0);
			return;
		}

		RECT iconRect;
		auto hr = Shell_NotifyIconGetRect(&g_niid, &iconRect);
		if (FAILED(hr))
		{
			LOG_HR(hr);
			return;
		}

		auto dpi = GetDpiForWindow(g_hWnd);

		SetWindowPos(g_hWnd, HWND_TOPMOST, iconRect.left, iconRect.top, 0, 0, SWP_HIDEWINDOW);
		g_xamlCanvas.Width(static_cast<float>((iconRect.right - iconRect.left) * USER_DEFAULT_SCREEN_DPI / dpi));
		g_xamlCanvas.Height(static_cast<float>((iconRect.bottom - iconRect.top) * USER_DEFAULT_SCREEN_DPI / dpi));

		g_xamlFlyout.ShowAt(g_xamlCanvas);
	});

	MenuFlyout menu;
	menu.Items().Append(settingsItem);
	menu.Items().Append(exitItem);
	menu.Opened([](const auto& sender, const auto&) {
		auto menuItems = sender.template as<MenuFlyout>().Items();
		auto itemsCount = menuItems.Size();
		if (itemsCount > 0)
		{
			menuItems.GetAt(itemsCount - 1).Focus(g_menuFocusState);
		}
		g_menuFocusState = FocusState::Unfocused;
	});
	menu.Closed([](const auto&, const auto&) {
		ShowWindow(g_hWnd, SW_HIDE);
	});

	g_xamlMenu = menu;
}

winrt::fire_and_forget ConnectDevice(DevicePicker picker, DeviceInformation device)
{
	auto ui = CaptureUi();
	auto const deviceId = std::wstring(device.Id());
	auto const generation = BeginAttempt(deviceId);
	auto const connectingOptions = DevicePickerDisplayStatusOptions::ShowProgress | DevicePickerDisplayStatusOptions::ShowDisconnectButton;

	// A new click replaces a connection that is already open. It does not close a
	// connection this same attempt is still opening. The first connect of a session
	// finds nothing here and starts immediately, same as v1.3.1.
	ReleaseTrackedConnection(deviceId);
	picker.SetDisplayStatus(device, _(L"Connecting"), connectingOptions);

	bool success = false;
	bool outerFailed = false;
	std::wstring errorMessage;
	int failures = 0;

	try
	{
		while (failures < kMaxAttempts)
		{
			if (g_shuttingDown || !IsCurrentAttempt(deviceId, generation))
				co_return;

			auto cooldown = CooldownRemaining(deviceId);
			if (cooldown.count() > 0)
			{
				co_await DelayOnUi(ui, cooldown);
				if (g_shuttingDown || !IsCurrentAttempt(deviceId, generation))
					co_return;
			}

			AudioPlaybackConnection connection = nullptr;
			bool retryable = true;
			bool opened = false;
			bool attemptFailed = false;
			std::wstring attemptMessage;
			uint32_t attemptCode = 0;
			try
			{
				connection = AudioPlaybackConnection::TryCreateFromId(device.Id());
				if (!connection)
				{
					errorMessage = _(L"Unknown error");
					retryable = false;
				}
				else
				{
					g_audioPlaybackConnections.insert_or_assign(deviceId, std::pair(device, connection));
					WatchConnection(connection, deviceId, generation, ui.queue);

					co_await connection.StartAsync();
					co_await ResumeOnUi(ui);
					if (g_shuttingDown || !IsCurrentAttempt(deviceId, generation))
					{
						if (IsCurrentConnection(deviceId, connection))
							ReleaseTrackedConnection(deviceId);
						co_return;
					}

					if (!IsCurrentConnection(deviceId, connection))
					{
						errorMessage = _(L"Unknown error");
						connection = nullptr;
					}
					else
					{
						auto result = co_await connection.OpenAsync();
						co_await ResumeOnUi(ui);
						if (g_shuttingDown || !IsCurrentAttempt(deviceId, generation))
						{
							if (IsCurrentConnection(deviceId, connection))
								ReleaseTrackedConnection(deviceId);
							co_return;
						}

						if (!IsCurrentConnection(deviceId, connection))
						{
							// The system dropped this attempt. That is a real failure.
							// Do not call it a timeout unless OpenAsync said so.
							errorMessage = _(L"Unknown error");
							connection = nullptr;
						}
						else switch (result.Status())
						{
						case AudioPlaybackConnectionOpenResultStatus::Success:
							opened = true;
							break;
						case AudioPlaybackConnectionOpenResultStatus::RequestTimedOut:
							errorMessage = _(L"The request timed out");
							break;
						case AudioPlaybackConnectionOpenResultStatus::DeniedBySystem:
							errorMessage = _(L"The operation was denied by the system");
							retryable = false;
							break;
						case AudioPlaybackConnectionOpenResultStatus::UnknownFailure:
							winrt::throw_hresult(result.ExtendedError());
							break;
						default:
							errorMessage = _(L"Unknown error");
							retryable = false;
							break;
						}
					}
				}
			}
			catch (winrt::hresult_error const& ex)
			{
				// co_await is not allowed in a catch block on this compiler.
				attemptFailed = true;
				attemptMessage = FormatHresult(ex);
				attemptCode = static_cast<uint32_t>(ex.code());
				LOG_CAUGHT_EXCEPTION();
			}

			if (attemptFailed)
			{
				co_await ResumeOnUi(ui);
				if (g_shuttingDown || !IsCurrentAttempt(deviceId, generation))
				{
					if (connection && IsCurrentConnection(deviceId, connection))
						ReleaseTrackedConnection(deviceId);
					co_return;
				}
				errorMessage = std::move(attemptMessage);
				retryable = IsRetryableHresult(attemptCode);
				opened = false;
			}

			if (g_shuttingDown || !IsCurrentAttempt(deviceId, generation))
			{
				if (connection && IsCurrentConnection(deviceId, connection))
					ReleaseTrackedConnection(deviceId);
				co_return;
			}

			// OpenAsync Success is the same outcome v1.3.1 showed as Connected.
			// Closing it to "try once more" makes the phone connect and drop in a loop.
			if (opened)
			{
				success = true;
				break;
			}

			if (connection && IsCurrentConnection(deviceId, connection))
				ReleaseTrackedConnection(deviceId);
			else if (connection)
			{
				try
				{
					connection.Close();
				}
				catch (winrt::hresult_error const&)
				{
					LOG_CAUGHT_EXCEPTION();
				}
			}

			if (!retryable)
				break;

			++failures;
			if (failures >= kMaxAttempts)
				break;

			// The next pass waits out the cooldown recorded by the close above.
			picker.SetDisplayStatus(device, _(L"Connecting"), connectingOptions);
		}
	}
	catch (winrt::hresult_error const&)
	{
		LOG_CAUGHT_EXCEPTION();
		outerFailed = true;
		if (errorMessage.empty())
			errorMessage = _(L"Unknown error");
	}

	if (outerFailed)
	{
		try
		{
			co_await ResumeOnUi(ui);
		}
		catch (winrt::hresult_error const&)
		{
			LOG_CAUGHT_EXCEPTION();
		}
	}

	if (g_shuttingDown || !IsCurrentAttempt(deviceId, generation))
		co_return;

	g_connecting.erase(deviceId);
	if (success && g_audioPlaybackConnections.find(deviceId) != g_audioPlaybackConnections.end())
	{
		g_deviceErrors.erase(deviceId);
		picker.SetDisplayStatus(device, _(L"Connected"), DevicePickerDisplayStatusOptions::ShowDisconnectButton);
	}
	else
	{
		if (errorMessage.empty())
			errorMessage = _(L"Unknown error");
		g_deviceErrors.insert_or_assign(deviceId, errorMessage);
		picker.SetDisplayStatus(device, errorMessage, DevicePickerDisplayStatusOptions::ShowRetryButton);
	}
}

winrt::fire_and_forget ConnectDevice(DevicePicker picker, std::wstring_view deviceId)
{
	auto ui = CaptureUi();
	auto id = std::wstring(deviceId);
	try
	{
		auto device = co_await DeviceInformation::CreateFromIdAsync(id);
		co_await ResumeOnUi(ui);
		if (g_shuttingDown || !device)
			co_return;
		ConnectDevice(picker, device);
	}
	catch (winrt::hresult_error const&)
	{
		LOG_CAUGHT_EXCEPTION();
	}
}

void SetupDevicePicker()
{
	g_devicePicker = DevicePicker();
	winrt::check_hresult(g_devicePicker.as<IInitializeWithWindow>()->Initialize(g_hWnd));

	g_devicePicker.Filter().SupportedDeviceSelectors().Append(AudioPlaybackConnection::GetDeviceSelector());
	g_devicePicker.DevicePickerDismissed([](const auto&, const auto&) {
		SetWindowPos(g_hWnd, nullptr, 0, 0, 0, 0, SWP_NOZORDER | SWP_HIDEWINDOW);
	});
	g_devicePicker.DeviceSelected([](const auto& sender, const auto& args) {
		ConnectDevice(sender, args.SelectedDevice());
	});
	g_devicePicker.DisconnectButtonClicked([](const auto& sender, const auto& args) {
		auto device = args.Device();
		CancelAttempt(std::wstring(device.Id()));
		sender.SetDisplayStatus(device, {}, DevicePickerDisplayStatusOptions::None);
	});
}

void SetupSvgIcon()
{
	auto hRes = FindResourceW(g_hInst, MAKEINTRESOURCEW(1), L"SVG");
	FAIL_FAST_LAST_ERROR_IF_NULL(hRes);

	auto size = SizeofResource(g_hInst, hRes);
	FAIL_FAST_LAST_ERROR_IF(size == 0);

	auto hResData = LoadResource(g_hInst, hRes);
	FAIL_FAST_LAST_ERROR_IF_NULL(hResData);

	auto svgData = reinterpret_cast<const char*>(LockResource(hResData));
	FAIL_FAST_IF_NULL_ALLOC(svgData);

	const std::string_view svg(svgData, size);
	const int width = GetSystemMetrics(SM_CXSMICON), height = GetSystemMetrics(SM_CYSMICON);

	g_hIconLight = SvgTohIcon(svg, width, height, { 0, 0, 0, 1 });
	g_hIconDark = SvgTohIcon(svg, width, height, { 1, 1, 1, 1 });
}

void UpdateNotifyIcon()
{
	DWORD value = 0, cbValue = sizeof(value);
	LOG_IF_WIN32_ERROR(RegGetValueW(HKEY_CURRENT_USER, LR"(Software\Microsoft\Windows\CurrentVersion\Themes\Personalize)", L"SystemUsesLightTheme", RRF_RT_REG_DWORD, nullptr, &value, &cbValue));
	g_nid.hIcon = value != 0 ? g_hIconLight : g_hIconDark;

	if (!Shell_NotifyIconW(NIM_MODIFY, &g_nid))
	{
		if (Shell_NotifyIconW(NIM_ADD, &g_nid))
		{
			FAIL_FAST_IF_WIN32_BOOL_FALSE(Shell_NotifyIconW(NIM_SETVERSION, &g_nid));
		}
		else
		{
			LOG_LAST_ERROR();
		}
	}
}
