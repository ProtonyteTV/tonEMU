// Plays LibretroHost's audio ring buffer on the default Windows output device (WASAPI, shared mode,
// event driven). The host only fills a ring buffer; without this nothing ever calls popAudio().
// 16-bit stereo at the core's sample rate: AUTOCONVERTPCM lets Windows resample to the device rate.
#pragma once
#ifdef _WIN32
#include "libretro_host.h"
#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>
#include <atomic>
#include <functional>
#include <thread>

namespace tonemu {

class AudioOut {
public:
    ~AudioOut() { stop(); }

    /** Called (on the audio thread) when the playing device is removed / the default output changes. */
    std::function<void()> onDeviceLost;

    void start(LibretroHost& host) {
        stop();
        run_ = true;
        thread_ = std::thread([this, &host] { loop(host); });
    }

    void stop() {
        run_ = false;
        if (thread_.joinable()) thread_.join();
    }

private:
    // Re-opens the default device whenever it goes away (headphones unplugged, default output
    // changed, driver reset). Before, the loop just kept failing and the game stayed silent.
    static DWORD rateOf(LibretroHost& host) {
        DWORD r = (DWORD)(host.sampleRate() + 0.5);
        return (r < 8000 || r > 192000) ? 44100 : r;
    }

    void loop(LibretroHost& host) {
        HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        while (run_) {
            // The rate is read again on every (re)open: a core can change it mid-game (SET_SYSTEM_AV_INFO),
            // and playing at the old rate made everything too fast / slow.
            const bool rateChanged = playOnce(host, rateOf(host));
            if (!rateChanged)
                for (int i = 0; i < 10 && run_; i++) Sleep(50); // short pause before trying again
        }
        if (SUCCEEDED(com)) CoUninitialize();
    }

    // Plays until stopped or until the device is lost / cannot be opened. Returns true when it ended
    // only because the core's sample rate changed (reopen right away).
    bool playOnce(LibretroHost& host, DWORD rate) {
        bool rateChanged = false;
        using Microsoft::WRL::ComPtr;
        ComPtr<IMMDeviceEnumerator> en;
        ComPtr<IMMDevice> dev;
        ComPtr<IAudioClient> client;
        ComPtr<IAudioRenderClient> render;
        HANDLE evt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        UINT32 bufFrames = 0;
        bool ok = evt &&
            SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) &&
            SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) &&
            SUCCEEDED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)client.GetAddressOf()));
        if (ok) {
            WAVEFORMATEX fmt{};
            fmt.wFormatTag = WAVE_FORMAT_PCM;
            fmt.nChannels = 2;
            fmt.nSamplesPerSec = rate;
            fmt.wBitsPerSample = 16;
            fmt.nBlockAlign = 4;
            fmt.nAvgBytesPerSec = rate * 4;
            ok = SUCCEEDED(client->Initialize(
                     AUDCLNT_SHAREMODE_SHARED,
                     AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                         AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                     500000 /* 50 ms */, 0, &fmt, nullptr)) &&
                 SUCCEEDED(client->SetEventHandle(evt)) &&
                 SUCCEEDED(client->GetBufferSize(&bufFrames)) &&
                 SUCCEEDED(client->GetService(IID_PPV_ARGS(&render)));
        }
        if (ok) {
            BYTE* p = nullptr;
            if (SUCCEEDED(render->GetBuffer(bufFrames, &p))) render->ReleaseBuffer(bufFrames, AUDCLNT_BUFFERFLAGS_SILENT);
            client->Start();
            while (run_) {
                WaitForSingleObject(evt, 100);
                if (rateOf(host) != rate) { rateChanged = true; break; }
                UINT32 pad = 0;
                HRESULT hr = client->GetCurrentPadding(&pad);
                if (FAILED(hr)) { // device invalidated: tell the app, then reopen
                    if (hr == AUDCLNT_E_DEVICE_INVALIDATED && run_ && onDeviceLost) onDeviceLost();
                    break;
                }
                if (pad >= bufFrames) continue;
                UINT32 n = bufFrames - pad;
                if (FAILED(render->GetBuffer(n, &p))) break;
                host.popAudio((int16_t*)p, n); // fills silence on underrun
                render->ReleaseBuffer(n, 0);
            }
            client->Stop();
        }
        if (evt) CloseHandle(evt);
        return rateChanged;
    }

    std::atomic<bool> run_{false};
    std::thread thread_;
};

} // namespace tonemu
#endif