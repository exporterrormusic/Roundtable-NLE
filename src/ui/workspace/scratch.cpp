// Local, temporary speech for the review. Production voice providers are independent.
#include <QString>
#include <windows.h>

#include <mmsystem.h>
#include <sapi.h>

#include <wrl/client.h>

using Microsoft::WRL::ComPtr;
namespace
{
HRESULT render(const QString &text, const QString &path, int rate)
{
    ComPtr<ISpVoice> voice;
    HRESULT hr = CoCreateInstance(CLSID_SpVoice, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&voice));
    if (FAILED(hr))
        return hr;
    ComPtr<ISpStream> stream;
    hr = CoCreateInstance(CLSID_SpStream, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&stream));
    if (FAILED(hr))
        return hr;
    WAVEFORMATEX fmt{WAVE_FORMAT_PCM, 1, 22050, 44100, 2, 16, 0};
    hr = stream->BindToFile(path.toStdWString().c_str(), SPFM_CREATE_ALWAYS, &SPDFID_WaveFormatEx, &fmt, 0);
    if (FAILED(hr))
        return hr;
    hr = voice->SetOutput(stream.Get(), FALSE);
    if (SUCCEEDED(hr))
        hr = voice->SetRate(rate);
    if (SUCCEEDED(hr))
        hr = voice->Speak(text.toStdWString().c_str(), SPF_IS_NOT_XML, nullptr);
    voice.Reset();
    stream->Close();
    return hr;
}
} // namespace
bool temporaryRead(const QString &text, const QString &path, int rate)
{
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)))
        return false;
    const auto hr = render(text, path, rate);
    CoUninitialize();
    return SUCCEEDED(hr);
}
bool auditionRead(const QString &path)
{
    return PlaySoundW(path.isEmpty() ? nullptr : path.toStdWString().c_str(), nullptr,
                      SND_FILENAME | SND_ASYNC | SND_NODEFAULT);
}
