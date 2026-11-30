#define NOMINMAX
#include <windows.h>
#include <roapi.h>
#include <shcore.h>
#include <shlwapi.h>
#include <systemmediatransportcontrolsinterop.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <mutex>
#include <string>

#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Media.h>
#include <winrt/Windows.Storage.Streams.h>

#include "apiFileManager.h"
#include "apiCore.h"
#include "apiMessages.h"
#include "apiPlayer.h"
#include "apiPlugin.h"

namespace {
using namespace winrt::Windows::Media;
using winrt::Windows::Foundation::TimeSpan;
using namespace winrt::Windows::Storage::Streams;
using Button = SystemMediaTransportControlsButton;

constexpr wchar_t WindowClass[] = L"AimpSmtcPlugin.Dispatch";
constexpr UINT ButtonMessage = WM_APP + 1;
constexpr UINT SeekMessage = WM_APP + 2;
constexpr UINT PlayerEventMessage = WM_APP + 3;
constexpr UINT_PTR RetryTimer = 1;
constexpr double TicksPerSecond = 10'000'000.0;
constexpr DWORD MaxCoverBytes = 32 * 1024 * 1024;

const GUID PluginIID =
    {0x41494D50, 0x506C, 0x7567, {0x69, 0x6E, 0, 0, 0, 0, 0, 0}};

std::wstring Tag(IAIMPFileInfo* info, int property) {
    winrt::com_ptr<IAIMPString> value;
    if (FAILED(info->GetValueAsObject(property, IID_IAIMPString, value.put_void())) ||
        !value || !value->GetData() || value->GetLength() <= 0) {
        return {};
    }
    return {value->GetData(), static_cast<size_t>(value->GetLength())};
}

uint32_t TagNumber(const std::wstring& value) {
    const auto first = value.find_first_not_of(L" \t");
    if (first == std::wstring::npos || value[first] < L'0' || value[first] > L'9') return 0;
    uint64_t number = 0;
    for (size_t i = first; i < value.size() && value[i] >= L'0' && value[i] <= L'9'; ++i) {
        number = number * 10 + (value[i] - L'0');
        if (number > (std::numeric_limits<uint32_t>::max)()) return 0;
    }
    return static_cast<uint32_t>(number);
}

RandomAccessStreamReference CoverFromBytes(const void* data, INT64 size) {
    if (!data || size <= 0 || size > MaxCoverBytes) return nullptr;
    winrt::com_ptr<IStream> stream;
    stream.attach(SHCreateMemStream(static_cast<const BYTE*>(data), static_cast<UINT>(size)));
    if (!stream) return nullptr;

    IRandomAccessStream randomStream{nullptr};
    winrt::check_hresult(CreateRandomAccessStreamOverStream(
        stream.get(), BSOS_DEFAULT, winrt::guid_of<IRandomAccessStream>(), winrt::put_abi(randomStream)));
    return RandomAccessStreamReference::CreateFromStream(randomStream);
}

RandomAccessStreamReference EmptyCover() {
    // Publish a transparent pixel so the shell replaces its cached thumbnail.
    static constexpr BYTE png[] = {
        0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00,
        0x00, 0x0D, 0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x01,
        0x00, 0x00, 0x00, 0x01, 0x08, 0x06, 0x00, 0x00, 0x00, 0x1F,
        0x15, 0xC4, 0x89, 0x00, 0x00, 0x00, 0x0B, 0x49, 0x44, 0x41,
        0x54, 0x78, 0x9C, 0x63, 0x60, 0x00, 0x02, 0x00, 0x00, 0x05,
        0x00, 0x01, 0xE9, 0xFA, 0xDC, 0xD8, 0x00, 0x00, 0x00, 0x00,
        0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60,
        0x82
    };
    return CoverFromBytes(png, sizeof(png));
}

struct CoverResult {
    winrt::com_ptr<IAIMPImage> image;
    winrt::com_ptr<IAIMPImageContainer> container;
};

struct CommandTarget {
    std::mutex mutex;
    HWND window = nullptr;

    void Post(UINT message, WPARAM first, LPARAM second = 0) {
        std::lock_guard<std::mutex> lock(mutex);
        if (window) PostMessageW(window, message, first, second);
    }
};

class Plugin final : public IAIMPPlugin, public IAIMPMessageHook {
    ULONG refs = 1;
    winrt::com_ptr<IAIMPCore> core;
    winrt::com_ptr<IAIMPServicePlayer> player;
    winrt::com_ptr<IAIMPServiceMessageDispatcher> dispatcher;
    SystemMediaTransportControls smtc{nullptr};
    winrt::event_token buttonToken{}, seekToken{};
    bool buttonRegistered = false, seekRegistered = false;
    bool apartmentOwned = false, hooked = false, classRegistered = false;
    HINSTANCE module = nullptr;
    HWND window = nullptr, mediaWindow = nullptr;
    std::shared_ptr<CommandTarget> commands;
    bool updatingMetadata = false;

    RandomAccessStreamReference ReadCover(IAIMPFileInfo* info) {
        CoverResult cover;
        info->GetValueAsObject(AIMP_FILEINFO_PROPID_ALBUMART, IID_IAIMPImageContainer,
                               cover.container.put_void());
        if (!cover.container) {
            info->GetValueAsObject(AIMP_FILEINFO_PROPID_ALBUMART, IID_IAIMPImage,
                                   cover.image.put_void());
        }
        if (cover.container) {
            auto thumbnail = CoverFromBytes(cover.container->GetData(), cover.container->GetDataSize());
            if (thumbnail) return thumbnail;
        }
        if (cover.image) {
            winrt::com_ptr<IAIMPMemoryStream> stream;
            if (SUCCEEDED(core->CreateObject(IID_IAIMPMemoryStream, stream.put_void())) && stream &&
                SUCCEEDED(cover.image->SaveToStream(stream.get(), AIMP_IMAGE_FORMAT_PNG))) {
                return CoverFromBytes(stream->GetData(), stream->GetSize());
            }
        }
        return nullptr;
    }

    void UpdateMetadata() {
        if (updatingMetadata) return;
        updatingMetadata = true;
        try {
            auto updater = smtc.DisplayUpdater();
            winrt::com_ptr<IAIMPFileInfo> info;
            RandomAccessStreamReference thumbnail{nullptr};
            if (SUCCEEDED(player->GetInfo(info.put())) && info) {
                try { thumbnail = ReadCover(info.get()); }
                catch (const winrt::hresult_error& error) { OutputDebugStringW(error.message().c_str()); }
            }

            updater.ClearAll();
            if (info) {
                auto title = Tag(info.get(), AIMP_FILEINFO_PROPID_TITLE);
                if (title.empty()) {
                    title = Tag(info.get(), AIMP_FILEINFO_PROPID_FILENAME);
                    if (title.find(L"://") == std::wstring::npos) {
                        const auto slash = title.find_last_of(L"\\/");
                        if (slash != std::wstring::npos) title.erase(0, slash + 1);
                    }
                }

                updater.Type(MediaPlaybackType::Music);
                auto music = updater.MusicProperties();
                music.Title(title);
                music.Artist(Tag(info.get(), AIMP_FILEINFO_PROPID_ARTIST));
                music.AlbumArtist(Tag(info.get(), AIMP_FILEINFO_PROPID_ALBUMARTIST));
                if (auto extended = music.try_as<IMusicDisplayProperties2>()) {
                    extended.AlbumTitle(Tag(info.get(), AIMP_FILEINFO_PROPID_ALBUM));
                    const auto genre = Tag(info.get(), AIMP_FILEINFO_PROPID_GENRE);
                    if (!genre.empty()) extended.Genres().Append(genre);
                    extended.TrackNumber(TagNumber(Tag(info.get(), AIMP_FILEINFO_PROPID_TRACKNUMBER)));
                }
                if (auto extended = music.try_as<IMusicDisplayProperties3>()) {
                    extended.AlbumTrackCount(TagNumber(Tag(info.get(), AIMP_FILEINFO_PROPID_TRACKTOTAL)));
                }
                updater.Thumbnail(thumbnail ? thumbnail : EmptyCover());
            }
            updater.Update();
        } catch (...) {
            updatingMetadata = false;
            throw;
        }
        updatingMetadata = false;
    }

    double Duration() const {
        double seconds = 0;
        if (FAILED(player->GetDuration(&seconds)) || !std::isfinite(seconds) ||
            seconds <= 0 || seconds >= static_cast<double>((std::numeric_limits<int64_t>::max)()) / TicksPerSecond) {
            return 0;
        }
        return seconds;
    }

    void UpdateTimeline() {
        const double duration = Duration();
        double position = 0;
        if (FAILED(player->GetPosition(&position)) || !std::isfinite(position)) position = 0;

        SystemMediaTransportControlsTimelineProperties timeline;
        const TimeSpan end{static_cast<int64_t>(duration * TicksPerSecond)};
        timeline.StartTime(TimeSpan{0});
        timeline.MinSeekTime(TimeSpan{0});
        timeline.Position(TimeSpan{static_cast<int64_t>(std::clamp(position, 0.0, duration) * TicksPerSecond)});
        timeline.MaxSeekTime(end);
        timeline.EndTime(end);
        smtc.UpdateTimelineProperties(timeline);
    }

    void UpdateStatus() {
        switch (player->GetState()) {
            case AIMP_PLAYER_STATE_PLAYING: smtc.PlaybackStatus(MediaPlaybackStatus::Playing); break;
            case AIMP_PLAYER_STATE_PAUSED: smtc.PlaybackStatus(MediaPlaybackStatus::Paused); break;
            default: smtc.PlaybackStatus(MediaPlaybackStatus::Stopped); break;
        }
    }

    void Disconnect() noexcept {
        if (!smtc) return;
        if (buttonRegistered) smtc.ButtonPressed(buttonToken);
        if (seekRegistered) smtc.PlaybackPositionChangeRequested(seekToken);
        try { smtc.IsEnabled(false); } catch (...) {}
        smtc = nullptr;
        mediaWindow = nullptr;
        buttonRegistered = seekRegistered = false;
    }

    void Connect() noexcept {
        HWND mainWindow = nullptr;
        if (FAILED(dispatcher->Send(AIMP_MSG_PROPERTY_HWND, AIMP_MPH_MAINFORM, &mainWindow)) ||
            !mainWindow || !IsWindow(mainWindow)) {
            Disconnect();
            return;
        }
        if (smtc && mainWindow == mediaWindow) return;
        Disconnect();

        try {
            auto interop = winrt::get_activation_factory<SystemMediaTransportControls,
                                                        ISystemMediaTransportControlsInterop>();
            winrt::check_hresult(interop->GetForWindow(mainWindow,
                winrt::guid_of<SystemMediaTransportControls>(), winrt::put_abi(smtc)));
            smtc.IsPlayEnabled(true);
            smtc.IsPauseEnabled(true);
            smtc.IsNextEnabled(true);
            smtc.IsPreviousEnabled(true);
            smtc.IsStopEnabled(true);

            buttonToken = smtc.ButtonPressed([target = commands](auto const&, auto const& args) {
                target->Post(ButtonMessage, static_cast<WPARAM>(args.Button()));
            });
            buttonRegistered = true;
            seekToken = smtc.PlaybackPositionChangeRequested([target = commands](auto const&, auto const& args) {
                const auto ticks = static_cast<uint64_t>(args.RequestedPlaybackPosition().count());
                target->Post(SeekMessage, static_cast<DWORD>(ticks), static_cast<DWORD>(ticks >> 32));
            });
            seekRegistered = true;

            mediaWindow = mainWindow;
            UpdateStatus();
            UpdateMetadata();
            UpdateTimeline();
            smtc.IsEnabled(true);
        } catch (...) {
            Disconnect();
        }
    }

    void HandleButton(Button button) {
        switch (button) {
            case Button::Play: dispatcher->Send(AIMP_MSG_CMD_PLAY, 0, nullptr); break;
            case Button::Pause: player->Pause(); break;
            case Button::Next: player->GoToNext(); break;
            case Button::Previous: player->GoToPrev(); break;
            case Button::Stop: player->Stop(); break;
            default: break;
        }
    }

    static LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM first, LPARAM second) {
        if (message == WM_NCCREATE) {
            auto create = reinterpret_cast<CREATESTRUCTW*>(second);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        }
        auto self = reinterpret_cast<Plugin*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (self) {
            if (message == WM_TIMER && first == RetryTimer) {
                self->Connect();
                return 0;
            }
            if (message == ButtonMessage) {
                if (self->smtc) self->HandleButton(static_cast<Button>(first));
                return 0;
            }
            if (message == PlayerEventMessage) {
                self->HandlePlayerEvent(static_cast<DWORD>(first));
                return 0;
            }
            if (message == SeekMessage) {
                if (self->smtc) {
                    const uint64_t ticks = (static_cast<uint64_t>(static_cast<DWORD>(second)) << 32) |
                                           static_cast<DWORD>(first);
                    const double duration = self->Duration();
                    if (duration > 0 && ticks <= (std::numeric_limits<int64_t>::max)()) {
                        self->player->SetPosition(std::min(ticks / TicksPerSecond, duration));
                    }
                }
                return 0;
            }
        }
        return DefWindowProcW(hwnd, message, first, second);
    }

public:
    HRESULT WINAPI QueryInterface(REFIID iid, void** result) override {
        if (!result) return E_POINTER;
        *result = nullptr;
        if (iid == IID_IUnknown || iid == PluginIID) *result = static_cast<IAIMPPlugin*>(this);
        else if (iid == IID_IAIMPMessageHook) *result = static_cast<IAIMPMessageHook*>(this);
        else return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }

    ULONG WINAPI AddRef() override { return InterlockedIncrement(&refs); }

    ULONG WINAPI Release() override {
        const ULONG remaining = InterlockedDecrement(&refs);
        if (!remaining) delete this;
        return remaining;
    }

    PChar WINAPI InfoGet(int index) override {
        switch (index) {
            case AIMP_PLUGIN_INFO_NAME: return const_cast<PChar>(L"AIMP SMTC Plugin");
            case AIMP_PLUGIN_INFO_AUTHOR: return const_cast<PChar>(L"Burcevi");
            default: return nullptr;
        }
    }

    DWORD WINAPI InfoGetCategories() override { return AIMP_PLUGIN_CATEGORY_ADDONS; }

    HRESULT WINAPI Initialize(IAIMPCore* host) override {
        if (!host) return E_INVALIDARG;
        try {
            const HRESULT apartment = RoInitialize(RO_INIT_SINGLETHREADED);
            if (apartment != RPC_E_CHANGED_MODE) winrt::check_hresult(apartment);
            apartmentOwned = SUCCEEDED(apartment);

            core.copy_from(host);
            winrt::check_hresult(core->QueryInterface(IID_IAIMPServicePlayer, player.put_void()));
            winrt::check_hresult(core->QueryInterface(IID_IAIMPServiceMessageDispatcher, dispatcher.put_void()));

            winrt::check_bool(GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, WindowClass, &module));
            WNDCLASSW cls{};
            cls.lpfnWndProc = WindowProc;
            cls.hInstance = module;
            cls.lpszClassName = WindowClass;
            winrt::check_bool(RegisterClassW(&cls) != 0);
            classRegistered = true;

            commands = std::make_shared<CommandTarget>();
            window = CreateWindowExW(0, WindowClass, L"", 0, 0, 0, 0, 0,
                                     HWND_MESSAGE, nullptr, module, this);
            winrt::check_bool(window != nullptr);
            commands->window = window;
            winrt::check_bool(SetTimer(window, RetryTimer, 1000, nullptr) != 0);
            winrt::check_hresult(dispatcher->Hook(this));
            hooked = true;
            Connect();
            return S_OK;
        } catch (...) {
            const HRESULT error = winrt::to_hresult();
            Finalize();
            return error;
        }
    }

    HRESULT WINAPI Finalize() override {
        if (hooked) dispatcher->Unhook(this);
        hooked = false;
        if (commands) {
            std::lock_guard<std::mutex> lock(commands->mutex);
            commands->window = nullptr;
        }
        Disconnect();
        if (window) {
            KillTimer(window, RetryTimer);
            DestroyWindow(window);
            window = nullptr;
        }
        if (classRegistered) UnregisterClassW(WindowClass, module);
        classRegistered = false;
        commands.reset();
        dispatcher = nullptr;
        player = nullptr;
        core = nullptr;
        if (apartmentOwned) RoUninitialize();
        apartmentOwned = false;
        return S_OK;
    }

    void WINAPI CoreMessage(DWORD message, INT32, void*, HRESULT*) override {
        switch (message) {
            case AIMP_MSG_EVENT_STREAM_START:
            case AIMP_MSG_EVENT_STREAM_START_SUBTRACK:
            case AIMP_MSG_EVENT_PLAYING_FILE_INFO:
            case AIMP_MSG_EVENT_PLAYER_STATE:
            case AIMP_MSG_EVENT_PLAYER_UPDATE_POSITION:
                commands->Post(PlayerEventMessage, message);
                break;
            default: break;
        }
    }

private:
    void HandlePlayerEvent(DWORD message) {
        if (!smtc) return;
        try {
            switch (message) {
                case AIMP_MSG_EVENT_STREAM_START:
                case AIMP_MSG_EVENT_STREAM_START_SUBTRACK:
                case AIMP_MSG_EVENT_PLAYING_FILE_INFO:
                    UpdateMetadata();
                    UpdateTimeline();
                    break;
                case AIMP_MSG_EVENT_PLAYER_STATE:
                    UpdateStatus();
                    UpdateTimeline();
                    break;
                case AIMP_MSG_EVENT_PLAYER_UPDATE_POSITION:
                    UpdateTimeline();
                    break;
                default: break;
            }
        } catch (const winrt::hresult_error& error) {
            OutputDebugStringW(error.message().c_str());
        } catch (...) {}
    }

    void WINAPI SystemNotification(int NotifyID, IUnknown* Data) override {}
    void WINAPI SystemNotification(int, IUnknown*) override {}
};
}

extern "C" HRESULT WINAPI AIMPPluginGetHeader(IAIMPPlugin** plugin) {
    if (!plugin) return E_POINTER;
    *plugin = new (std::nothrow) Plugin();
    return *plugin ? S_OK : E_OUTOFMEMORY;
}
