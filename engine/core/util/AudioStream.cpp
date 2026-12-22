// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include "AudioStream.h"

#include "dr_flac.h"
#include "dr_mp3.h"
#include "dr_wav.h"
#include "stb_vorbis.h"

#include <algorithm>
#include <cmath>
#include <cstring>

using namespace doriax;

namespace{
    constexpr unsigned int blockFrames = 512;

    class WavDecoder: public AudioStream::Decoder {
    private:
        drwav wav;
        bool opened;

    public:
        WavDecoder(const std::vector<unsigned char>& file): opened(drwav_init_memory(&wav, file.data(), file.size(), nullptr)){}
        ~WavDecoder() override { if (opened) drwav_uninit(&wav); }

        unsigned int getChannels() const override { return opened ? wav.channels : 0; }
        unsigned int getSampleRate() const override { return wav.sampleRate; }
        uint64_t countFrames() override { return wav.totalPCMFrameCount; }
        unsigned int read(float* samples, unsigned int frames) override { return (unsigned int)drwav_read_pcm_frames_f32(&wav, frames, samples); }
        bool seek(unsigned int frame) override { return drwav_seek_to_pcm_frame(&wav, frame); }
    };

    class Mp3Decoder: public AudioStream::Decoder {
    private:
        drmp3 mp3;
        bool opened;

    public:
        Mp3Decoder(const std::vector<unsigned char>& file): opened(drmp3_init_memory(&mp3, file.data(), file.size(), nullptr)){}
        ~Mp3Decoder() override { if (opened) drmp3_uninit(&mp3); }

        unsigned int getChannels() const override { return opened ? mp3.channels : 0; }
        unsigned int getSampleRate() const override { return mp3.sampleRate; }
        uint64_t countFrames() override { return drmp3_get_pcm_frame_count(&mp3); }
        unsigned int read(float* samples, unsigned int frames) override { return (unsigned int)drmp3_read_pcm_frames_f32(&mp3, frames, samples); }
        bool seek(unsigned int frame) override { return drmp3_seek_to_pcm_frame(&mp3, frame); }
    };

    class FlacDecoder: public AudioStream::Decoder {
    private:
        drflac* flac;

    public:
        FlacDecoder(const std::vector<unsigned char>& file): flac(drflac_open_memory(file.data(), file.size(), nullptr)){}
        ~FlacDecoder() override { drflac_close(flac); }

        unsigned int getChannels() const override { return flac ? flac->channels : 0; }
        unsigned int getSampleRate() const override { return flac->sampleRate; }
        uint64_t countFrames() override { return flac->totalPCMFrameCount; }
        unsigned int read(float* samples, unsigned int frames) override { return (unsigned int)drflac_read_pcm_frames_f32(flac, frames, samples); }
        bool seek(unsigned int frame) override { return drflac_seek_to_pcm_frame(flac, frame); }
    };

    class VorbisDecoder: public AudioStream::Decoder {
    private:
        stb_vorbis* vorbis;

    public:
        VorbisDecoder(const std::vector<unsigned char>& file): vorbis(stb_vorbis_open_memory(file.data(), (int)file.size(), nullptr, nullptr)){}
        ~VorbisDecoder() override { stb_vorbis_close(vorbis); }

        // the ones past the limit are dropped
        unsigned int getChannels() const override { return vorbis ? std::min(stb_vorbis_get_info(vorbis).channels, MAX_CHANNELS) : 0; }
        unsigned int getSampleRate() const override { return stb_vorbis_get_info(vorbis).sample_rate; }
        uint64_t countFrames() override { return stb_vorbis_stream_length_in_samples(vorbis); }
        unsigned int read(float* samples, unsigned int frames) override {
            const int channels = (int)getChannels();
            return stb_vorbis_get_samples_float_interleaved(vorbis, channels, samples, frames * channels);
        }
        bool seek(unsigned int frame) override { return frame == 0 ? stb_vorbis_seek_start(vorbis) : stb_vorbis_seek(vorbis, frame); }
    };

    class AudioStreamInstance: public SoLoud::AudioSourceInstance {
    private:
        std::unique_ptr<AudioStream::Decoder> decoder;
        const unsigned int frames;
        unsigned int offset = 0;

    public:
        AudioStreamInstance(std::unique_ptr<AudioStream::Decoder> decoder, unsigned int frames): decoder(std::move(decoder)), frames(frames){}

        // each channel goes in its own part of the buffer
        unsigned int getAudio(float* buffer, unsigned int samplesToRead, unsigned int bufferSize) override {
            float block[blockFrames * MAX_CHANNELS];
            unsigned int done = 0;
            while (done < samplesToRead){
                const unsigned int wanted = std::min(blockFrames, samplesToRead - done);
                const unsigned int count = decoder->read(block, wanted);
                for (unsigned int c = 0; c < mChannels; c++){
                    for (unsigned int i = 0; i < count; i++){
                        buffer[c * bufferSize + done + i] = block[i * mChannels + c];
                    }
                }
                done += count;
                if (count < wanted){
                    offset = frames;
                    return done;
                }
            }
            offset += done;
            return done;
        }

        bool hasEnded() override {
            return offset >= frames;
        }

        SoLoud::result seek(SoLoud::time seconds, float* scratch, unsigned int scratchSize) override {
            const double frame = std::floor(seconds * mBaseSamplerate);
            // out of the sound, it starts over
            if (!(frame > 0 && frame < frames) || !decoder->seek((unsigned int)frame)){
                return rewind();
            }
            offset = (unsigned int)frame;
            mStreamPosition = frame / mBaseSamplerate;
            return SoLoud::SO_NO_ERROR;
        }

        SoLoud::result rewind() override {
            decoder->seek(0);
            offset = 0;
            mStreamPosition = 0;
            return SoLoud::SO_NO_ERROR;
        }
    };
}

AudioStream::~AudioStream(){
    // its voices read the file
    stop();
}

std::unique_ptr<AudioStream::Decoder> AudioStream::createDecoder() const{
    auto startsWith = [this](const char* tag){ return file.size() > 4 && std::memcmp(file.data(), tag, 4) == 0; };

    if (startsWith("RIFF")) return std::make_unique<WavDecoder>(file);
    if (startsWith("OggS")) return std::make_unique<VorbisDecoder>(file);
    if (startsWith("fLaC")) return std::make_unique<FlacDecoder>(file);
    return std::make_unique<Mp3Decoder>(file);
}

SoLoud::result AudioStream::load(const unsigned char* data, unsigned int size){
    stop();
    file.assign(data, data + size);

    std::unique_ptr<Decoder> decoder = createDecoder();
    if (decoder->getChannels() == 0 || decoder->getChannels() > MAX_CHANNELS){
        return SoLoud::FILE_LOAD_FAILED;
    }

    mChannels = decoder->getChannels();
    mBaseSamplerate = (float)decoder->getSampleRate();
    frames = (unsigned int)decoder->countFrames();
    return SoLoud::SO_NO_ERROR;
}

double AudioStream::getLength() const{
    return mBaseSamplerate > 0 ? frames / (double)mBaseSamplerate : 0;
}

SoLoud::AudioSourceInstance* AudioStream::createInstance(){
    return new AudioStreamInstance(createDecoder(), frames);
}
