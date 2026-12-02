#include "pch.h"
#include <algorithm>
#include "NES/HdPacks/OggReader.h"
#include "NES/HdPacks/OggMixer.h"

enum class OggPlaybackOptions
{
	None = 0x00,
	Loop = 0x01
};

OggMixer::OggMixer()
{
}

void OggMixer::Reset(uint32_t sampleRate)
{
	_bgm.reset();
	_sfx.clear();
	_sfxVolume = 128;
	_bgmVolume = 128;
	_options = 0;
	_sampleRate = sampleRate;
	_paused = false;
}


bool OggMixer::GetOptions()
{
	bool loop = (_options & (int)OggPlaybackOptions::Loop) != 0;
	return loop;
}

void OggMixer::SetPlaybackOptions(uint8_t options)
{
	_options = options;
	
	bool loop = (options & (int)OggPlaybackOptions::Loop) != 0;
	if(_bgm) {
		_bgm->SetLoopFlag(loop);
	}
}

void OggMixer::SetPausedFlag(bool paused)
{
	_paused = paused;
}

void OggMixer::StopBgm()
{
	_bgm.reset();
}

void OggMixer::StopSfx()
{
	_sfx.clear();
}

void OggMixer::SetBgmVolume(uint8_t volume)
{
	_bgmVolume = volume;
}

void OggMixer::SetSfxVolume(uint8_t volume)
{
	_sfxVolume = volume;
}

bool OggMixer::IsBgmPlaying()
{
	return !_paused && _bgm;
}

bool OggMixer::IsSfxPlaying()
{
	return _sfx.size() > 0;
}

void OggMixer::SetSampleRate(int sampleRate)
{
	_sampleRate = sampleRate;
	if(_bgm) {
		_bgm->SetSampleRate(sampleRate);
	}
	for(SfxInstance& sfx : _sfx) {
		sfx.Reader->SetSampleRate(sampleRate);
	}
}

bool OggMixer::Play(string filename, bool isSfx, uint32_t startOffset, uint32_t loopPosition)
{
	shared_ptr<OggReader> reader(new OggReader());
	bool loop = !isSfx && (_options & (int)OggPlaybackOptions::Loop) != 0;
	if(reader->Init(filename, loop, _sampleRate, startOffset, loopPosition)) {
		if(isSfx) {
			_sfx.push_back({ reader, 0 });
		} else {
			_bgm = reader;
		}
		return true;
	}
	return false;
}

bool OggMixer::Play(shared_ptr<vector<uint8_t>> audioData, bool isSfx, uint32_t startOffset, uint32_t loopPosition)
{
	shared_ptr<OggReader> reader(new OggReader());
	bool loop = !isSfx && (_options & (int)OggPlaybackOptions::Loop) != 0;
	if(reader->Init(audioData, loop, _sampleRate, startOffset, loopPosition)) {
		if(isSfx) {
			_sfx.push_back({ reader, 0 });
		} else {
			_bgm = reader;
		}
		return true;
	}
	return false;
}

bool OggMixer::PlaySfxTagged(string filename, int tag, bool loop)
{
	shared_ptr<OggReader> reader(new OggReader());
	if(reader->Init(filename, loop, _sampleRate, 0, 0)) {
		_sfx.push_back({ reader, tag });
		return true;
	}
	return false;
}

bool OggMixer::PlaySfxTagged(shared_ptr<vector<uint8_t>> audioData, int tag, bool loop)
{
	shared_ptr<OggReader> reader(new OggReader());
	if(reader->Init(audioData, loop, _sampleRate, 0, 0)) {
		_sfx.push_back({ reader, tag });
		return true;
	}
	return false;
}

int OggMixer::CountSfxTagged(int tag)
{
	int count = 0;
	for(const SfxInstance& sfx : _sfx) {
		if(sfx.Tag == tag && !sfx.Reader->IsPlaybackOver()) {
			count++;
		}
	}
	return count;
}

void OggMixer::StopSfxTagged(int tag)
{
	_sfx.erase(std::remove_if(_sfx.begin(), _sfx.end(), [tag](const SfxInstance& sfx) { return sfx.Tag == tag; }), _sfx.end());
}

void OggMixer::SetSfxTaggedLoop(int tag, bool loop)
{
	for(SfxInstance& sfx : _sfx) {
		if(sfx.Tag == tag) {
			sfx.Reader->SetLoopFlag(loop);
		}
	}
}

int OggMixer::GetBgmOffset()
{
	if(_bgm) {
		return _bgm->GetOffset();
	} else {
		return -1;
	}
}

void OggMixer::MixAudio(int16_t* out, uint32_t sampleCount, uint32_t sampleRate)
{
	if(_bgm && !_paused) {
		_bgm->SetSampleRate(sampleRate);
		_bgm->ApplySamples(out, sampleCount, _bgmVolume);
		if(_bgm->IsPlaybackOver()) {
			_bgm.reset();
		}
	}
	for(SfxInstance& sfx : _sfx) {
		sfx.Reader->SetSampleRate(sampleRate);
		sfx.Reader->ApplySamples(out, sampleCount, _sfxVolume);
	}
	_sfx.erase(std::remove_if(_sfx.begin(), _sfx.end(), [](const SfxInstance& sfx) { return sfx.Reader->IsPlaybackOver(); }), _sfx.end());
}
