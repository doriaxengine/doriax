// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#ifndef AUDIOSTREAM_H
#define AUDIOSTREAM_H

// soloud.h includes windows.h on MSVC
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "soloud.h"

#include <cstdint>
#include <memory>
#include <vector>

namespace doriax {

    // A sound decoded while it plays, its file stays compressed in memory
    class AudioStream: public SoLoud::AudioSource {
    public:
        // reads one of the file formats, each voice has its own
        class Decoder {
        public:
            virtual ~Decoder() = default;

            virtual unsigned int getChannels() const = 0;
            virtual unsigned int getSampleRate() const = 0;
            // it can go through the whole file
            virtual uint64_t countFrames() = 0;
            // interleaved, less than asked at the end
            virtual unsigned int read(float* samples, unsigned int frames) = 0;
            virtual bool seek(unsigned int frame) = 0;
        };

    private:
        std::vector<unsigned char> file;
        unsigned int frames = 0;

        std::unique_ptr<Decoder> createDecoder() const;

    public:
        ~AudioStream() override;

        SoLoud::result load(const unsigned char* data, unsigned int size);
        double getLength() const;

        SoLoud::AudioSourceInstance* createInstance() override;
    };

}

#endif //AUDIOSTREAM_H
