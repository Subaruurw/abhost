// ABHost - minimal A/B host: VB-CABLE capture -> one VST3 plugin -> output device.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>
#include <commdlg.h>
#include <mmsystem.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <shlobj.h>
#include <atomic>
#include <string>
#include <vector>
#include <thread>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <cmath>

#include "public.sdk/source/vst/hosting/module.h"
#include "public.sdk/source/vst/hosting/plugprovider.h"
#include "public.sdk/source/vst/hosting/hostclasses.h"
#include "public.sdk/source/vst/hosting/processdata.h"
#include "public.sdk/source/vst/hosting/parameterchanges.h"
#include "public.sdk/source/vst/hosting/eventlist.h"
#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "pluginterfaces/vst/ivstprocesscontext.h"
#include "pluginterfaces/vst/vstspeaker.h"
#include "pluginterfaces/gui/iplugview.h"

using namespace Steinberg;
using namespace Steinberg::Vst;

static const int BLOCK = 512;
static const wchar_t* APPNAME = L"ABHost";

static std::wstring widen(const std::string& s)
{
	if (s.empty()) return L"";
	int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
	std::wstring w(n, 0);
	MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
	w.resize(n ? n - 1 : 0);
	return w;
}
static std::string narrow(const std::wstring& s)
{
	if (s.empty()) return "";
	int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), -1, nullptr, 0, nullptr, nullptr);
	std::string r(n, 0);
	WideCharToMultiByte(CP_UTF8, 0, s.c_str(), -1, &r[0], n, nullptr, nullptr);
	r.resize(n ? n - 1 : 0);
	return r;
}

static FILE* gLog = nullptr;
static void logf_(const char* fmt, ...)
{
	if (!gLog) return;
	va_list a; va_start(a, fmt); vfprintf(gLog, fmt, a); va_end(a);
	fputc('\n', gLog); fflush(gLog);
}

//----------------------------------------------------------------------------------------------
// Host side objects handed to the plugin
//----------------------------------------------------------------------------------------------
static IPtr<HostApplication> gHostApp;
static ParameterChangeTransfer gParamXfer(512);   // controller edits -> audio thread

class HostHandler : public IComponentHandler, public IPlugFrame
{
public:
	HWND editorWnd = nullptr;
	bool inResize = false;
	tresult PLUGIN_API queryInterface(const TUID iid, void** obj) override
	{
		if (FUnknownPrivate::iidEqual(iid, FUnknown::iid) || FUnknownPrivate::iidEqual(iid, IComponentHandler::iid))
		{ *obj = static_cast<IComponentHandler*>(this); return kResultOk; }
		if (FUnknownPrivate::iidEqual(iid, IPlugFrame::iid))
		{ *obj = static_cast<IPlugFrame*>(this); return kResultOk; }
		*obj = nullptr; return kNoInterface;
	}
	uint32 PLUGIN_API addRef() override { return 1000; }
	uint32 PLUGIN_API release() override { return 1000; }
	tresult PLUGIN_API beginEdit(ParamID) override { return kResultOk; }
	tresult PLUGIN_API performEdit(ParamID id, ParamValue v) override { gParamXfer.addChange(id, v, 0); return kResultOk; }
	tresult PLUGIN_API endEdit(ParamID) override { return kResultOk; }
	tresult PLUGIN_API restartComponent(int32) override { return kResultOk; }
	tresult PLUGIN_API resizeView(IPlugView* view, ViewRect* r) override;
};
static HostHandler gHandler;

//----------------------------------------------------------------------------------------------
// Plugin wrapper
//----------------------------------------------------------------------------------------------
struct Plugin
{
	VST3::Hosting::Module::Ptr module;
	IPtr<PlugProvider> provider;
	IPtr<IComponent> comp;
	IPtr<IAudioProcessor> proc;
	IPtr<IEditController> ctrl;
	IPtr<IPlugView> view;
	HostProcessData pd;
	ParameterChanges inPC{64}, outPC{64};
	EventList inEv{16}, outEv{16};
	ProcessContext ctx{};
	std::string name, vendor, path;
	int inCh = 2, outCh = 2;
	bool processing = false;
	float inL[BLOCK], inR[BLOCK], outL[BLOCK], outR[BLOCK];
	float dummy[BLOCK];
	int64 pos = 0;

	~Plugin() { teardown(); }

	void teardown()
	{
		if (view) { view->removed(); view->setFrame(nullptr); view = nullptr; }
		if (proc && processing) proc->setProcessing(false);
		processing = false;
		if (comp) comp->setActive(false);
		pd.unprepare();
		proc = nullptr; ctrl = nullptr; comp = nullptr;
		provider = nullptr;   // terminates + disconnects
		module = nullptr;
	}

	bool load(const std::string& p, double rate, std::string& err)
	{
		path = p;
		module = VST3::Hosting::Module::create(p, err);
		if (!module) return false;
		auto& factory = module->getFactory();
		auto infos = factory.classInfos(); const VST3::Hosting::ClassInfo* found = nullptr;
		for (auto& ci : infos)
			if (ci.category() == kVstAudioEffectClass) { found = &ci; break; }
		if (!found) { err = "No audio effect class in module"; return false; }
		name = found->name();
		vendor = found->vendor();
		provider = owned(new PlugProvider(factory, *found, true));
		if (!provider->initialize()) { err = "Plugin initialize failed"; return false; }
		comp = provider->getComponentPtr();
		ctrl = provider->getControllerPtr();
		{ IAudioProcessor* raw = nullptr; if (comp->queryInterface(IAudioProcessor::iid, (void**)&raw) == kResultOk) proc = owned(raw); }
		if (!proc) { err = "No IAudioProcessor"; return false; }
		if (ctrl) ctrl->setComponentHandler(&gHandler);

		if (proc->canProcessSampleSize(kSample32) != kResultTrue) { err = "No 32-bit float support"; return false; }

		// stereo in / stereo out where possible
		int32 nIn = comp->getBusCount(kAudio, kInput), nOut = comp->getBusCount(kAudio, kOutput);
		if (nOut < 1) { err = "Plugin has no audio output"; return false; }
		{
			SpeakerArrangement st = SpeakerArr::kStereo;
			std::vector<SpeakerArrangement> ins(nIn, SpeakerArr::kEmpty), outs(nOut, SpeakerArr::kEmpty);
			// keep other buses at their current arrangement
			for (int i = 0; i < nIn; i++) proc->getBusArrangement(kInput, i, ins[i]);
			for (int i = 0; i < nOut; i++) proc->getBusArrangement(kOutput, i, outs[i]);
			if (nIn > 0) ins[0] = st;
			outs[0] = st;
			proc->setBusArrangements(nIn ? ins.data() : nullptr, nIn, outs.data(), nOut);
		}
		SpeakerArrangement a = 0;
		inCh = 0; outCh = 2;
		if (nIn > 0) { proc->getBusArrangement(kInput, 0, a); inCh = SpeakerArr::getChannelCount(a); }
		proc->getBusArrangement(kOutput, 0, a); outCh = SpeakerArr::getChannelCount(a);
		for (int i = 0; i < nIn; i++) comp->activateBus(kAudio, kInput, i, i == 0);
		for (int i = 0; i < nOut; i++) comp->activateBus(kAudio, kOutput, i, i == 0);

		ProcessSetup setup{};
		setup.processMode = kRealtime;
		setup.symbolicSampleSize = kSample32;
		setup.maxSamplesPerBlock = BLOCK;
		setup.sampleRate = rate;
		if (proc->setupProcessing(setup) != kResultOk) { err = "setupProcessing failed"; return false; }
		if (comp->setActive(true) != kResultOk) { err = "setActive failed"; return false; }
		if (!pd.prepare(*comp, 0, kSample32)) { err = "prepare buffers failed"; return false; }
		// disable all but first buses in the process data
		for (int i = 0; i < pd.numInputs; i++)
		{
			if (i == 0) { for (int c = 0; c < pd.inputs[0].numChannels; c++) pd.inputs[0].channelBuffers32[c] = (c == 1 ? inR : (c == 0 ? inL : dummy)); }
			else { pd.inputs[i].numChannels = 0; pd.inputs[i].channelBuffers32 = nullptr; }
		}
		for (int i = 0; i < pd.numOutputs; i++)
		{
			if (i == 0) { for (int c = 0; c < pd.outputs[0].numChannels; c++) pd.outputs[0].channelBuffers32[c] = (c == 1 ? outR : (c == 0 ? outL : dummy)); }
			else { pd.outputs[i].numChannels = 0; pd.outputs[i].channelBuffers32 = nullptr; }
		}
		pd.processMode = kRealtime;
		pd.symbolicSampleSize = kSample32;
		pd.numSamples = BLOCK;
		pd.inputParameterChanges = &inPC;
		pd.outputParameterChanges = &outPC;
		pd.inputEvents = &inEv;
		pd.outputEvents = &outEv;
		pd.processContext = &ctx;
		ctx.sampleRate = rate;
		ctx.state = ProcessContext::kPlaying;
		ctx.tempo = 120; ctx.timeSigNumerator = 4; ctx.timeSigDenominator = 4;
		ctx.state |= ProcessContext::kTempoValid | ProcessContext::kTimeSigValid;
		proc->setProcessing(true);
		processing = true;
		return true;
	}

	// audio thread. in: BLOCK frames L/R -> out
	void process(const float* iL, const float* iR, float* oL, float* oR)
	{
		memcpy(inL, iL, sizeof(float) * BLOCK);
		memcpy(inR, iR, sizeof(float) * BLOCK);
		if (inCh == 1) for (int i = 0; i < BLOCK; i++) inL[i] = 0.5f * (iL[i] + iR[i]);
		memset(outL, 0, sizeof(float) * BLOCK); memset(outR, 0, sizeof(float) * BLOCK);
		// plugin output buffers are our own members
		inPC.clearQueue(); outPC.clearQueue(); inEv.clear(); outEv.clear();
		gParamXfer.transferChangesTo(inPC);
		ctx.projectTimeSamples = pos; ctx.continousTimeSamples = pos; pos += BLOCK;
		for (int i = 0; i < pd.numOutputs; i++) pd.outputs[i].silenceFlags = 0;
		tresult r = proc->process(pd);
		if (r != kResultOk && r != kResultTrue) { memcpy(oL, iL, sizeof(float) * BLOCK); memcpy(oR, iR, sizeof(float) * BLOCK); return; }
		memcpy(oL, this->outL, sizeof(float) * BLOCK);
		memcpy(oR, outCh == 1 ? this->outL : this->outR, sizeof(float) * BLOCK);
	}
};

//----------------------------------------------------------------------------------------------
// App state
//----------------------------------------------------------------------------------------------
struct DevInfo { std::wstring id, name; };

static HINSTANCE gInst;
static HWND gMain, gInCombo, gOutCombo, gPlugName, gBypass, gStartBtn, gStatus, gOpenBtn;
static std::vector<DevInfo> gIns, gOuts;

static CRITICAL_SECTION gPlugLock;
static Plugin* gPlugin = nullptr;        // owned; swapped under gPlugLock
static std::atomic<bool> gBypassFlag{false};
static std::atomic<bool> gRun{false};
static std::thread gThread;
static double gRate = 48000;

static std::atomic<int> gXruns{0}, gInFill{0}, gOutFill{0}, gActiveRate{0};
static std::atomic<bool> gAudioFailed{false};
static wchar_t gAudioErr[256] = L"";

static HWND gEditorWnd = nullptr;
static std::wstring gSettingsPath;

//---------------------------------------------------------------- recorder
// Audio thread pushes (in block, out block) pairs into a lock-free SPSC ring; a writer thread writes the WAVs.
struct Recorder
{
	static const int SLOTS = 512;                       // 512 blocks = ~5.5 s of slack at 48 kHz
	struct Slot { float in[BLOCK * 2]; float out[BLOCK * 2]; };
	std::vector<Slot> slots{SLOTS};
	std::atomic<size_t> wr{0}, rd{0};
	std::atomic<bool> on{false};                        // producer pushes while true
	std::atomic<bool> finish{false};
	std::atomic<long long> blocks{0};                   // blocks pushed (audio thread)
	std::atomic<int> dropped{0};
	std::atomic<int> nToggles{0};
	long long toggleAt[256]; bool toggleTo[256];
	bool lastBypass = false, startBypass = false;
	std::thread th;
	FILE *fi = nullptr, *fo = nullptr;
	long long framesWritten = 0;
	std::wstring base, pluginName, pluginPath;
	double rate = 48000;

	static void hdr(FILE* f, double rate, long long frames)
	{
		unsigned dataBytes = (unsigned)(frames * 8);
		unsigned char h[58]; memset(h, 0, sizeof h);
		auto u32 = [&](int o, unsigned v) { memcpy(h + o, &v, 4); };
		auto u16 = [&](int o, unsigned short v) { memcpy(h + o, &v, 2); };
		memcpy(h, "RIFF", 4); u32(4, 50 + dataBytes); memcpy(h + 8, "WAVE", 4);
		memcpy(h + 12, "fmt ", 4); u32(16, 18); u16(20, 3); u16(22, 2); u32(24, (unsigned)rate);
		u32(28, (unsigned)rate * 8); u16(32, 8); u16(34, 32); u16(36, 0);
		memcpy(h + 38, "fact", 4); u32(42, 4); u32(46, (unsigned)frames);
		memcpy(h + 50, "data", 4); u32(54, dataBytes);
		fseek(f, 0, SEEK_SET); fwrite(h, 1, sizeof h, f);
	}
	bool start(double r, const std::wstring& pName, const std::wstring& pPath, bool bypass)
	{
		wchar_t up[MAX_PATH]; GetEnvironmentVariableW(L"USERPROFILE", up, MAX_PATH);
		std::wstring dir = std::wstring(up) + L"\\Music"; CreateDirectoryW(dir.c_str(), nullptr);
		dir += L"\\ABHost"; CreateDirectoryW(dir.c_str(), nullptr);
		SYSTEMTIME t; GetLocalTime(&t);
		wchar_t n[64]; swprintf_s(n, L"\\%04d%02d%02d-%02d%02d%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
		base = dir + n; rate = r; pluginName = pName; pluginPath = pPath;
		_wfopen_s(&fi, (base + L"_in.wav").c_str(), L"wb");
		_wfopen_s(&fo, (base + L"_out.wav").c_str(), L"wb");
		if (!fi || !fo) { if (fi) fclose(fi); if (fo) fclose(fo); fi = fo = nullptr; return false; }
		hdr(fi, rate, 0); hdr(fo, rate, 0);
		wr = rd = 0; blocks = 0; dropped = 0; nToggles = 0; framesWritten = 0; finish = false;
		lastBypass = startBypass = bypass;
		th = std::thread([this] { writer(); });
		on = true;
		return true;
	}
	// audio thread
	void push(const float* iL, const float* iR, const float* oL, const float* oR, bool bypass)
	{
		if (!on) return;
		if (bypass != lastBypass)
		{
			int k = nToggles.load();
			if (k < 256) { toggleAt[k] = blocks.load() * BLOCK; toggleTo[k] = bypass; nToggles = k + 1; }
			lastBypass = bypass;
		}
		size_t w = wr.load(), r = rd.load();
		if (w - r >= (size_t)SLOTS) { dropped++; return; }      // writer too slow: block not recorded
		Slot& s = slots[w % SLOTS];
		for (int i = 0; i < BLOCK; i++) { s.in[2 * i] = iL[i]; s.in[2 * i + 1] = iR[i]; s.out[2 * i] = oL[i]; s.out[2 * i + 1] = oR[i]; }
		wr.store(w + 1);
		blocks++;
	}
	void writer()
	{
		while (true)
		{
			size_t r = rd.load(), w = wr.load();
			if (r == w) { if (finish) break; Sleep(15); continue; }
			Slot& s = slots[r % SLOTS];
			fwrite(s.in, 4, BLOCK * 2, fi); fwrite(s.out, 4, BLOCK * 2, fo);
			framesWritten += BLOCK;
			rd.store(r + 1);
		}
	}
	void stop()
	{
		if (!th.joinable()) return;
		on = false; Sleep(60);          // let a push in flight finish
		finish = true; th.join();
		hdr(fi, rate, framesWritten); hdr(fo, rate, framesWritten);
		fclose(fi); fclose(fo); fi = fo = nullptr;
		FILE* f = nullptr; _wfopen_s(&f, (base + L"_info.txt").c_str(), L"wb");
		if (f)
		{
			std::string s = "ABHost recording\r\n";
			s += "plugin name: " + narrow(pluginName) + "\r\nplugin path: " + narrow(pluginPath) + "\r\n";
			char b[256];
			snprintf(b, sizeof b, "sample rate: %d Hz\r\nblock size: %d frames\r\nframes written: %lld (%.2f s)\r\nblocks dropped (writer too slow): %d\r\n",
			         (int)rate, BLOCK, framesWritten, framesWritten / rate, dropped.load());
			s += b;
			s += std::string("bypass at start: ") + (startBypass ? "ON" : "OFF") + "\r\n";
			int k = nToggles.load();
			if (!k) s += "bypass toggles: none\r\n";
			for (int i = 0; i < k; i++)
			{ snprintf(b, sizeof b, "bypass toggle at sample %lld (block boundary): %s\r\n", toggleAt[i], toggleTo[i] ? "ON" : "OFF"); s += b; }
			s += "in.wav = signal entering the plugin; out.wav = signal played; same start sample.\r\n";
			fwrite(s.data(), 1, s.size(), f); fclose(f);
		}
	}
};
static Recorder gRec;
static HWND gRecBtn;

//---------------------------------------------------------------- settings
static std::wstring iniGet(const wchar_t* key)
{
	wchar_t buf[2048] = L"";
	GetPrivateProfileStringW(L"ABHost", key, L"", buf, 2048, gSettingsPath.c_str());
	return buf;
}
static void iniPut(const wchar_t* key, const std::wstring& v)
{
	WritePrivateProfileStringW(L"ABHost", key, v.c_str(), gSettingsPath.c_str());
}

//---------------------------------------------------------------- devices
static void enumDevices(EDataFlow flow, std::vector<DevInfo>& out)
{
	out.clear();
	IMMDeviceEnumerator* en = nullptr;
	if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void**)&en))) return;
	IMMDeviceCollection* col = nullptr;
	if (SUCCEEDED(en->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &col)))
	{
		UINT n = 0; col->GetCount(&n);
		for (UINT i = 0; i < n; i++)
		{
			IMMDevice* d = nullptr;
			if (FAILED(col->Item(i, &d))) continue;
			LPWSTR id = nullptr; d->GetId(&id);
			IPropertyStore* ps = nullptr;
			DevInfo di; if (id) di.id = id;
			if (SUCCEEDED(d->OpenPropertyStore(STGM_READ, &ps)))
			{
				PROPVARIANT v; PropVariantInit(&v);
				if (SUCCEEDED(ps->GetValue(PKEY_Device_FriendlyName, &v)) && v.vt == VT_LPWSTR) di.name = v.pwszVal;
				PropVariantClear(&v); ps->Release();
			}
			CoTaskMemFree(id);
			out.push_back(di);
			d->Release();
		}
		col->Release();
	}
	en->Release();
}

static bool hasCable(const std::wstring& n) { return n.find(L"CABLE") != std::wstring::npos; }

static void fillCombo(HWND cb, const std::vector<DevInfo>& v, int sel)
{
	SendMessageW(cb, CB_RESETCONTENT, 0, 0);
	for (auto& d : v) SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)d.name.c_str());
	if (sel < 0 && !v.empty()) sel = 0;
	SendMessageW(cb, CB_SETCURSEL, sel, 0);
}

static double renderRate(const std::wstring& id)
{
	double r = 48000;
	IMMDeviceEnumerator* en = nullptr;
	if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void**)&en))) return r;
	IMMDevice* d = nullptr;
	if (SUCCEEDED(en->GetDevice(id.c_str(), &d)))
	{
		IAudioClient* ac = nullptr;
		if (SUCCEEDED(d->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&ac)))
		{
			WAVEFORMATEX* f = nullptr;
			if (SUCCEEDED(ac->GetMixFormat(&f)) && f) { r = f->nSamplesPerSec; CoTaskMemFree(f); }
			ac->Release();
		}
		d->Release();
	}
	en->Release();
	return r;
}

//---------------------------------------------------------------- audio thread
struct Ring
{
	std::vector<float> l, r; size_t cap = 0, rd = 0, cnt = 0;
	void init(size_t c) { cap = c; l.assign(c, 0); r.assign(c, 0); rd = cnt = 0; }
	void push(float a, float b) { if (cnt == cap) { rd = (rd + 1) % cap; cnt--; } size_t w = (rd + cnt) % cap; l[w] = a; r[w] = b; cnt++; }
	bool pop(float& a, float& b) { if (!cnt) return false; a = l[rd]; b = r[rd]; rd = (rd + 1) % cap; cnt--; return true; }
	void drop(size_t n) { if (n > cnt) n = cnt; rd = (rd + n) % cap; cnt -= n; }
};

static void audioFail(const wchar_t* m)
{
	wcsncpy_s(gAudioErr, m, _TRUNCATE);
	gAudioFailed = true;
}

static void audioMain(std::wstring inId, std::wstring outId, double rate)
{
	CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	timeBeginPeriod(1);
	IMMDeviceEnumerator* en = nullptr;
	IMMDevice *dIn = nullptr, *dOut = nullptr;
	IAudioClient *acIn = nullptr, *acOut = nullptr;
	IAudioCaptureClient* cap = nullptr;
	IAudioRenderClient* ren = nullptr;
	WAVEFORMATEX fmt{};
	fmt.wFormatTag = WAVE_FORMAT_IEEE_FLOAT; fmt.nChannels = 2; fmt.nSamplesPerSec = (DWORD)rate;
	fmt.wBitsPerSample = 32; fmt.nBlockAlign = 8; fmt.nAvgBytesPerSec = (DWORD)rate * 8;
	const DWORD flags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
	UINT32 outBuf = 0;
	HRESULT hr;
	do {
		hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void**)&en);
		if (FAILED(hr)) { audioFail(L"Enumerator failed"); break; }
		if (FAILED(en->GetDevice(inId.c_str(), &dIn))) { audioFail(L"Input device not found"); break; }
		if (FAILED(en->GetDevice(outId.c_str(), &dOut))) { audioFail(L"Output device not found"); break; }
		if (FAILED(dIn->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&acIn))) { audioFail(L"Input activate failed"); break; }
		if (FAILED(dOut->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&acOut))) { audioFail(L"Output activate failed"); break; }
		hr = acIn->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 400000, 0, &fmt, nullptr);
		if (FAILED(hr)) { audioFail(L"Input init failed (format)"); break; }
		hr = acOut->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 400000, 0, &fmt, nullptr);
		if (FAILED(hr)) { audioFail(L"Output init failed (format / device busy)"); break; }
		if (FAILED(acIn->GetService(__uuidof(IAudioCaptureClient), (void**)&cap))) { audioFail(L"Capture service failed"); break; }
		if (FAILED(acOut->GetService(__uuidof(IAudioRenderClient), (void**)&ren))) { audioFail(L"Render service failed"); break; }
		acOut->GetBufferSize(&outBuf);
		gActiveRate = (int)rate;

		const size_t TARGET = 768, DRIFT_MAX = TARGET + 1024;
		Ring inQ, outQ; inQ.init(16384); outQ.init(16384);
		float bl[BLOCK], br[BLOCK], ol[BLOCK], or_[BLOCK];
		float lastL = 0, lastR = 0;
		bool primed = false;
		acIn->Start();
		bool outStarted = false;
		std::vector<float> zero(BLOCK * 2, 0.f);

		while (gRun)
		{
			// capture
			UINT32 pkt = 0;
			while (SUCCEEDED(cap->GetNextPacketSize(&pkt)) && pkt)
			{
				BYTE* data = nullptr; UINT32 n = 0; DWORD fl = 0;
				if (FAILED(cap->GetBuffer(&data, &n, &fl, nullptr, nullptr))) break;
				const float* f = (const float*)data;
				for (UINT32 i = 0; i < n; i++)
				{
					if (fl & AUDCLNT_BUFFERFLAGS_SILENT) inQ.push(0, 0);
					else inQ.push(f[2 * i], f[2 * i + 1]);
				}
				cap->ReleaseBuffer(n);
			}
			if (inQ.cnt > 4096) inQ.drop(inQ.cnt - 1024);
			// process
			while (inQ.cnt >= (size_t)BLOCK)
			{
				for (int i = 0; i < BLOCK; i++) inQ.pop(bl[i], br[i]);
				bool done = false;
				bool byp = gBypassFlag.load();
					if (!byp && TryEnterCriticalSection(&gPlugLock))
				{
					if (gPlugin) { gPlugin->process(bl, br, ol, or_); done = true; }
					LeaveCriticalSection(&gPlugLock);
				}
				if (!done) { memcpy(ol, bl, sizeof(ol)); memcpy(or_, br, sizeof(or_)); }
				gRec.push(bl, br, ol, or_, byp);
					for (int i = 0; i < BLOCK; i++) outQ.push(ol[i], or_[i]);
			}
			// drift: too much queued -> drop a frame
			if (outQ.cnt > DRIFT_MAX) outQ.drop(1);
			// render
			UINT32 pad = 0;
			if (SUCCEEDED(acOut->GetCurrentPadding(&pad)))
			{
				UINT32 avail = outBuf - pad;
				if (!primed && outQ.cnt >= TARGET) primed = true;
				if (avail > 0)
				{
					BYTE* data = nullptr;
					if (SUCCEEDED(ren->GetBuffer(avail, &data)))
					{
						float* o = (float*)data;
						if (!primed) memset(o, 0, avail * 8);
						else
						{
							bool under = false;
							for (UINT32 i = 0; i < avail; i++)
							{
								float a, b;
								if (outQ.pop(a, b)) { lastL = a; lastR = b; }
								else { under = true; a = lastL; b = lastR; }   // repeat last frame
								o[2 * i] = a; o[2 * i + 1] = b;
							}
							if (under) { gXruns++; primed = false; }
						}
						ren->ReleaseBuffer(avail, 0);
						if (!outStarted) { acOut->Start(); outStarted = true; }
					}
				}
			}
			gInFill = (int)inQ.cnt; gOutFill = (int)outQ.cnt;
			Sleep(3);
		}
		acIn->Stop();
		if (outStarted) acOut->Stop();
	} while (0);
	if (ren) ren->Release();
	if (cap) cap->Release();
	if (acIn) acIn->Release();
	if (acOut) acOut->Release();
	if (dIn) dIn->Release();
	if (dOut) dOut->Release();
	if (en) en->Release();
	timeEndPeriod(1);
	CoUninitialize();
}

//---------------------------------------------------------------- plugin UI helpers
static void setPluginLabel(const std::wstring& s) { SetWindowTextW(gPlugName, s.c_str()); }

static LRESULT CALLBACK EditorProc(HWND h, UINT m, WPARAM w, LPARAM l);

static void closeEditor()
{
	if (gEditorWnd) { DestroyWindow(gEditorWnd); gEditorWnd = nullptr; }
	gHandler.editorWnd = nullptr;
}

static bool openEditor()
{
	if (!gPlugin || !gPlugin->ctrl) return false;
	if (gEditorWnd) { SetForegroundWindow(gEditorWnd); return true; }
	IPtr<IPlugView> v = owned(gPlugin->ctrl->createView(ViewType::kEditor));
	if (!v) return false;
	if (v->isPlatformTypeSupported(kPlatformTypeHWND) != kResultTrue) return false;
	ViewRect r{};
	v->getSize(&r);
	DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
	if (v->canResize() == kResultTrue) style |= WS_THICKFRAME | WS_MAXIMIZEBOX;
	RECT rc{0, 0, r.getWidth(), r.getHeight()};
	AdjustWindowRect(&rc, style, FALSE);
	std::wstring title = widen(gPlugin->name);
	gEditorWnd = CreateWindowExW(0, L"ABHostEditor", title.c_str(), style, CW_USEDEFAULT, CW_USEDEFAULT,
	                             rc.right - rc.left, rc.bottom - rc.top, nullptr, nullptr, gInst, nullptr);
	if (!gEditorWnd) return false;
	gHandler.editorWnd = gEditorWnd;
	gPlugin->view = v;
	v->setFrame(&gHandler);
	ShowWindow(gEditorWnd, SW_SHOWNORMAL);
	if (v->attached(gEditorWnd, kPlatformTypeHWND) != kResultOk)
	{
		gPlugin->view = nullptr; v->setFrame(nullptr);
		DestroyWindow(gEditorWnd); gEditorWnd = nullptr; return false;
	}
	return true;
}

tresult PLUGIN_API HostHandler::resizeView(IPlugView* view, ViewRect* r)
{
	if (!editorWnd || !r || inResize) return kResultFalse;
	inResize = true;
	DWORD style = (DWORD)GetWindowLongW(editorWnd, GWL_STYLE);
	RECT rc{0, 0, r->getWidth(), r->getHeight()};
	AdjustWindowRect(&rc, style, FALSE);
	SetWindowPos(editorWnd, nullptr, 0, 0, rc.right - rc.left, rc.bottom - rc.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
	if (view) { ViewRect cur{}; view->getSize(&cur); if (cur.getWidth() != r->getWidth() || cur.getHeight() != r->getHeight()) view->onSize(r); }
	inResize = false;
	return kResultTrue;
}

static LRESULT CALLBACK EditorProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
	switch (m)
	{
	case WM_SIZE:
		if (gPlugin && gPlugin->view && !gHandler.inResize && w != SIZE_MINIMIZED)
		{
			RECT c; GetClientRect(h, &c);
			ViewRect vr{0, 0, c.right, c.bottom};
			gHandler.inResize = true;
			gPlugin->view->onSize(&vr);
			gHandler.inResize = false;
		}
		return 0;
	case WM_CLOSE:
		closeEditor();
		return 0;
	case WM_DESTROY:
	{
		if (gPlugin && gPlugin->view)
		{
			EnterCriticalSection(&gPlugLock);
			IPtr<IPlugView> v = gPlugin->view; gPlugin->view = nullptr;
			LeaveCriticalSection(&gPlugLock);
			v->removed(); v->setFrame(nullptr);
		}
		gEditorWnd = nullptr;
		return 0;
	}
	}
	return DefWindowProcW(h, m, w, l);
}

// Load (or reload) the plugin at path. Audio keeps running (pass-through meanwhile).
static bool loadPlugin(const std::wstring& wpath, std::wstring& errOut)
{
	bool reopen = gEditorWnd != nullptr;
	closeEditor();
	// tear down the old one under the lock; audio thread passes through
	EnterCriticalSection(&gPlugLock);
	Plugin* old = gPlugin; gPlugin = nullptr;
	LeaveCriticalSection(&gPlugLock);
	delete old;
	setPluginLabel(L"(loading...)");
	UpdateWindow(gPlugName);

	wchar_t sel[2048] = L"";
	int cs = (int)SendMessageW(gOutCombo, CB_GETCURSEL, 0, 0);
	double rate = gActiveRate > 0 ? (double)gActiveRate.load() : (cs >= 0 && cs < (int)gOuts.size() ? renderRate(gOuts[cs].id) : 48000.0);
	(void)sel;
	gRate = rate;

	Plugin* p = new Plugin();
	std::string err;
	bool ok = false;
	try { ok = p->load(narrow(wpath), rate, err); }
	catch (...) { err = "Exception while loading"; ok = false; }
	if (!ok)
	{
		delete p;
		errOut = widen(err);
		setPluginLabel(L"(failed: " + errOut + L")");
		return false;
	}
	EnterCriticalSection(&gPlugLock);
	gPlugin = p;
	LeaveCriticalSection(&gPlugLock);
	wchar_t b[64]; swprintf_s(b, L"  [%d in / %d out]", p->inCh, p->outCh);
	setPluginLabel(widen(p->name) + L" (" + widen(p->vendor) + L")" + b);
	if (reopen) openEditor();
	return true;
}

//---------------------------------------------------------------- start / stop
static void stopRecording()
{
	gRec.stop();
	SendMessageW(gRecBtn, BM_SETCHECK, BST_UNCHECKED, 0);
}

static void toggleRecording()
{
	if (gRec.th.joinable()) { stopRecording(); return; }
	if (!gRun) { MessageBoxW(gMain, L"Start the audio first.", APPNAME, MB_OK); SendMessageW(gRecBtn, BM_SETCHECK, BST_UNCHECKED, 0); return; }
	bool ok = gRec.start((double)gActiveRate.load(), gPlugin ? widen(gPlugin->name) : L"(none)", gPlugin ? widen(gPlugin->path) : L"", gBypassFlag.load());
	SendMessageW(gRecBtn, BM_SETCHECK, ok ? BST_CHECKED : BST_UNCHECKED, 0);
	if (!ok) MessageBoxW(gMain, L"Cannot create the files in Music\\ABHost.", APPNAME, MB_OK);
}

static void stopAudio()
{
	if (!gRun) return;
	if (gRec.th.joinable()) stopRecording();
	gRun = false;
	if (gThread.joinable()) gThread.join();
	SetWindowTextW(gStartBtn, L"Start");
	EnableWindow(gInCombo, TRUE); EnableWindow(gOutCombo, TRUE);
}

static void startAudio()
{
	int i = (int)SendMessageW(gInCombo, CB_GETCURSEL, 0, 0), o = (int)SendMessageW(gOutCombo, CB_GETCURSEL, 0, 0);
	if (i < 0 || o < 0 || i >= (int)gIns.size() || o >= (int)gOuts.size()) return;
	double rate = renderRate(gOuts[o].id);
	gAudioFailed = false; gXruns = 0; gActiveRate = 0;
	if (gPlugin && gRate != rate) { std::wstring e; loadPlugin(widen(gPlugin->path), e); }
	gRate = rate;
	gRun = true;
	gThread = std::thread(audioMain, gIns[i].id, gOuts[o].id, rate);
	SetWindowTextW(gStartBtn, L"Stop");
	EnableWindow(gInCombo, FALSE); EnableWindow(gOutCombo, FALSE);
}

static void saveSettings()
{
	int i = (int)SendMessageW(gInCombo, CB_GETCURSEL, 0, 0), o = (int)SendMessageW(gOutCombo, CB_GETCURSEL, 0, 0);
	if (i >= 0 && i < (int)gIns.size()) iniPut(L"input", gIns[i].id);
	if (o >= 0 && o < (int)gOuts.size()) iniPut(L"output", gOuts[o].id);
	iniPut(L"plugin", gPlugin ? widen(gPlugin->path) : iniGet(L"plugin"));
	iniPut(L"bypass", gBypassFlag ? L"1" : L"0");
}

static void doLoadAndSave(const std::wstring& path)
{
	std::wstring e;
	if (loadPlugin(path, e)) saveSettings();
	else { iniPut(L"plugin", path); MessageBoxW(gMain, e.c_str(), APPNAME, MB_OK | MB_ICONWARNING); }
}

static void browseFile()
{
	wchar_t f[2048] = L"";
	OPENFILENAMEW o{}; o.lStructSize = sizeof(o); o.hwndOwner = gMain;
	o.lpstrFilter = L"VST3 plugin (*.vst3)\0*.vst3\0All files\0*.*\0";
	o.lpstrFile = f; o.nMaxFile = 2048; o.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
	o.lpstrInitialDir = L"C:\\Program Files\\Common Files\\VST3";
	if (GetOpenFileNameW(&o)) doLoadAndSave(f);
}

static void browseFolder()
{
	IFileDialog* fd = nullptr;
	if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&fd)))) return;
	DWORD fl = 0; fd->GetOptions(&fl); fd->SetOptions(fl | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
	if (SUCCEEDED(fd->Show(gMain)))
	{
		IShellItem* it = nullptr;
		if (SUCCEEDED(fd->GetResult(&it)))
		{
			PWSTR p = nullptr;
			if (SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &p))) { doLoadAndSave(p); CoTaskMemFree(p); }
			it->Release();
		}
	}
	fd->Release();
}

//---------------------------------------------------------------- main window
enum { ID_IN = 100, ID_OUT, ID_LOAD, ID_FOLDER, ID_RELOAD, ID_OPEN, ID_BYPASS, ID_START, ID_STATUS, ID_REC, ID_TIMER = 1 };

static void updateStatus()
{
	wchar_t b[400];
	if (gAudioFailed) { swprintf_s(b, L"Audio error: %s", gAudioErr); }
	else if (gRun) swprintf_s(b, L"Running | %d Hz | block %d | in %d / out %d frames | xruns %d%s", gActiveRate.load(), BLOCK,
	                          gInFill.load(), gOutFill.load(), gXruns.load(), gBypassFlag ? L" | BYPASS" : L"");
	else swprintf_s(b, L"Stopped");
	if (gRec.on) { int s = (int)(gRec.blocks.load() * BLOCK / (gRec.rate > 0 ? gRec.rate : 48000)); wchar_t r[40]; swprintf_s(r, L"  |  REC %02d:%02d", s / 60, s % 60); wcscat_s(b, r); }
	SetWindowTextW(gStatus, b);
}

static LRESULT CALLBACK MainProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
	switch (m)
	{
	case WM_COMMAND:
		switch (LOWORD(w))
		{
		case ID_LOAD: browseFile(); break;
		case ID_FOLDER: browseFolder(); break;
		case ID_RELOAD:
			if (gPlugin) { std::wstring e, p = widen(gPlugin->path); if (!loadPlugin(p, e)) MessageBoxW(h, e.c_str(), APPNAME, MB_OK); }
			break;
		case ID_OPEN: if (!openEditor()) MessageBoxW(h, L"No plugin loaded or it has no editor.", APPNAME, MB_OK); break;
		case ID_BYPASS: gBypassFlag = SendMessageW(gBypass, BM_GETCHECK, 0, 0) == BST_CHECKED; saveSettings(); break;
		case ID_REC: toggleRecording(); break;
		case ID_START: if (gRun) stopAudio(); else startAudio(); saveSettings(); break;
		case ID_IN: case ID_OUT:
			if (HIWORD(w) == CBN_SELCHANGE) saveSettings();
			break;
		}
		return 0;
	case WM_TIMER: updateStatus(); return 0;
	case WM_CLOSE: DestroyWindow(h); return 0;
	case WM_DESTROY: PostQuitMessage(0); return 0;
	}
	return DefWindowProcW(h, m, w, l);
}

static HWND mk(const wchar_t* cls, const wchar_t* txt, DWORD style, int x, int y, int w, int h, int id)
{
	HWND c = CreateWindowExW(0, cls, txt, WS_CHILD | WS_VISIBLE | style, x, y, w, h, gMain, (HMENU)(INT_PTR)id, gInst, nullptr);
	SendMessageW(c, WM_SETFONT, (WPARAM)GetStockObject(DEFAULT_GUI_FONT), TRUE);
	return c;
}

static int pickDevice(const std::vector<DevInfo>& v, const std::wstring& savedId, bool input)
{
	for (size_t i = 0; i < v.size(); i++) if (!savedId.empty() && v[i].id == savedId) return (int)i;
	if (input) { for (size_t i = 0; i < v.size(); i++) if (v[i].name.find(L"CABLE Output") != std::wstring::npos) return (int)i; return 0; }
	// output: default render device unless it is a CABLE one
	std::wstring defName;
	IMMDeviceEnumerator* en = nullptr; std::wstring defId;
	if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void**)&en)))
	{
		IMMDevice* d = nullptr;
		if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &d))) { LPWSTR id = nullptr; if (SUCCEEDED(d->GetId(&id))) { defId = id; CoTaskMemFree(id); } d->Release(); }
		en->Release();
	}
	for (size_t i = 0; i < v.size(); i++) if (v[i].id == defId && !hasCable(v[i].name)) return (int)i;
	for (size_t i = 0; i < v.size(); i++) if (!hasCable(v[i].name)) return (int)i;
	return 0;
}

int WINAPI wWinMain(HINSTANCE hi, HINSTANCE, PWSTR cmd, int)
{
	gInst = hi;
	OleInitialize(nullptr);
	InitializeCriticalSection(&gPlugLock);

	// command line: --test <plugin> [seconds]
	int argc = 0; LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
	std::wstring testPlugin; int testSecs = 0; bool testMode = false;
	for (int i = 1; i < argc; i++)
	{
		if (!wcscmp(argv[i], L"--test") && i + 1 < argc) { testMode = true; testPlugin = argv[++i]; if (i + 1 < argc) testSecs = _wtoi(argv[++i]); }
	}
	wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
	std::wstring exeDir = exe; exeDir = exeDir.substr(0, exeDir.find_last_of(L'\\'));
	if (testMode) { _wfopen_s(&gLog, (exeDir + L"\\test.log").c_str(), L"w"); }

	wchar_t ad[MAX_PATH]; GetEnvironmentVariableW(L"APPDATA", ad, MAX_PATH);
	std::wstring dir = std::wstring(ad) + L"\\ABHost";
	CreateDirectoryW(dir.c_str(), nullptr);
	gSettingsPath = dir + L"\\settings.ini";

	gHostApp = owned(new HostApplication());
	PluginContextFactory::instance().setPluginContext(gHostApp.get());

	WNDCLASSW wc{}; wc.lpfnWndProc = MainProc; wc.hInstance = hi; wc.lpszClassName = L"ABHostMain";
	wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1); wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
	RegisterClassW(&wc);
	WNDCLASSW we{}; we.lpfnWndProc = EditorProc; we.hInstance = hi; we.lpszClassName = L"ABHostEditor";
	we.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH); we.hCursor = LoadCursor(nullptr, IDC_ARROW);
	RegisterClassW(&we);

	RECT rc{0, 0, 560, 230};
	AdjustWindowRect(&rc, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE);
	gMain = CreateWindowExW(0, L"ABHostMain", L"ABHost - A/B plugin host", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
	                        CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left, rc.bottom - rc.top, nullptr, nullptr, hi, nullptr);
	mk(L"STATIC", L"Input (capture):", 0, 12, 14, 100, 18, 0);
	gInCombo = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 120, 10, 428, 200, ID_IN);
	mk(L"STATIC", L"Output (playback):", 0, 12, 46, 104, 18, 0);
	gOutCombo = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, 120, 42, 428, 200, ID_OUT);
	mk(L"BUTTON", L"Load plugin...", WS_TABSTOP, 12, 78, 104, 26, ID_LOAD);
	mk(L"BUTTON", L"Folder...", WS_TABSTOP, 120, 78, 70, 26, ID_FOLDER);
	mk(L"BUTTON", L"Reload (Ctrl+R)", WS_TABSTOP, 194, 78, 110, 26, ID_RELOAD);
	gOpenBtn = mk(L"BUTTON", L"Open plugin window", WS_TABSTOP, 308, 78, 130, 26, ID_OPEN);
	gPlugName = mk(L"STATIC", L"(no plugin)", SS_LEFTNOWORDWRAP, 12, 114, 536, 20, 0);
	gBypass = mk(L"BUTTON", L"Bypass", BS_AUTOCHECKBOX | WS_TABSTOP, 12, 144, 90, 22, ID_BYPASS);
	gRecBtn = mk(L"BUTTON", L"Record", BS_AUTOCHECKBOX | BS_PUSHLIKE | WS_TABSTOP, 336, 140, 100, 30, ID_REC);
	gStartBtn = mk(L"BUTTON", L"Start", BS_DEFPUSHBUTTON | WS_TABSTOP, 448, 140, 100, 30, ID_START);
	gStatus = mk(L"STATIC", L"Stopped", 0, 12, 190, 536, 34, ID_STATUS);

	enumDevices(eCapture, gIns);
	enumDevices(eRender, gOuts);
	fillCombo(gInCombo, gIns, pickDevice(gIns, iniGet(L"input"), true));
	fillCombo(gOutCombo, gOuts, pickDevice(gOuts, iniGet(L"output"), false));
	if (iniGet(L"bypass") == L"1") { gBypassFlag = true; SendMessageW(gBypass, BM_SETCHECK, BST_CHECKED, 0); }
	ShowWindow(gMain, testMode ? SW_SHOWNOACTIVATE : SW_SHOWNORMAL);
	SetTimer(gMain, ID_TIMER, 250, nullptr);

	if (testMode)
	{
		logf_("INPUTS:");  for (auto& d : gIns) logf_("  %s", narrow(d.name).c_str());
		logf_("OUTPUTS:"); for (auto& d : gOuts) logf_("  %s", narrow(d.name).c_str());
		int ii = (int)SendMessageW(gInCombo, CB_GETCURSEL, 0, 0), oo = (int)SendMessageW(gOutCombo, CB_GETCURSEL, 0, 0);
		logf_("selected in : %s", narrow(gIns[ii].name).c_str());
		logf_("selected out: %s", narrow(gOuts[oo].name).c_str());
	}
	else
	{
		std::wstring p = testPlugin.empty() ? iniGet(L"plugin") : testPlugin;
		if (argc > 1 && wcscmp(argv[1], L"--test")) p = argv[1];
		if (!p.empty() && GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) { std::wstring e; loadPlugin(p, e); }
	}

	ULONGLONG t0 = GetTickCount64();
	int phase = 0;
	if (testMode)
	{
		std::wstring e;
		bool ok = loadPlugin(testPlugin, e);
		logf_("load: %d  name='%s' vendor='%s' in=%d out=%d  %s", ok, gPlugin ? gPlugin->name.c_str() : "", gPlugin ? gPlugin->vendor.c_str() : "",
		      gPlugin ? gPlugin->inCh : 0, gPlugin ? gPlugin->outCh : 0, narrow(e).c_str());
		if (ok) { bool eo = openEditor(); logf_("editor opened: %d", eo); }
		startAudio();
		Sleep(500); toggleRecording(); logf_("recording: %d", (int)gRec.th.joinable());
		t0 = GetTickCount64();
	}

	MSG msg;
	while (true)
	{
		while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
		{
			if (msg.message == WM_QUIT) goto done;
			if (msg.message == WM_KEYDOWN && msg.wParam == 'R' && (GetKeyState(VK_CONTROL) & 0x8000) && (GetKeyState(VK_SHIFT) & 0x8000)) { PostMessageW(gMain, WM_COMMAND, ID_REC, 0); continue; }
			if (msg.message == WM_KEYDOWN && msg.wParam == 'R' && (GetKeyState(VK_CONTROL) & 0x8000)) { PostMessageW(gMain, WM_COMMAND, ID_RELOAD, 0); continue; }
			if (!IsDialogMessageW(gMain, &msg)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
		}
		if (testMode)
		{
			ULONGLONG el = GetTickCount64() - t0;
			if (phase == 0 && el > (ULONGLONG)testSecs * 500)
			{
				std::wstring e; bool ok = loadPlugin(testPlugin, e);
				logf_("reload while running: %d (editor open: %d) in=%d out=%d xruns=%d", ok, gEditorWnd != nullptr, gInFill.load(), gOutFill.load(), gXruns.load());
				phase = 1;
			}
			if (phase == 1 && el > (ULONGLONG)testSecs * 1000)
			{
				logf_("status: running=%d rate=%d inFill=%d outFill=%d xruns=%d failed=%d %s", (int)gRun, gActiveRate.load(), gInFill.load(), gOutFill.load(), gXruns.load(),
				      (int)gAudioFailed, narrow(gAudioErr).c_str());
				gBypassFlag = true; Sleep(500); gBypassFlag = false;
				stopAudio(); closeEditor();
				logf_("done");
				PostMessageW(gMain, WM_CLOSE, 0, 0);
				phase = 2;
			}
		}
		MsgWaitForMultipleObjects(0, nullptr, FALSE, 15, QS_ALLINPUT);
	}
done:
	stopAudio();
	closeEditor();
	EnterCriticalSection(&gPlugLock);
	Plugin* old = gPlugin; gPlugin = nullptr;
	LeaveCriticalSection(&gPlugLock);
	delete old;
	if (gLog) fclose(gLog);
	OleUninitialize();
	return 0;
}

