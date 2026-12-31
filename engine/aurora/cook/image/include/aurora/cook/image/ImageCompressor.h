//
// Plugin-backed LDR block compression via ImageBlockEncoderRegistry.
// Compresses one RGBA8 mip at a time into a CompressedImage.
//

#pragma once

#include <aurora/cook/image/ImageBuildConfig.h>
#include <aurora/cook/image/ImageProcess.h>

#include <string>

namespace sky::aurora::cook {

    class ImageCompressor : public ImageProcess {
    public:
        struct Payload {
            ImageObjectPtr     image;
            CompressedImagePtr compressed;
            ImageBuildConfig   config;
            uint32_t           mip      = 0;
            bool               hasAlpha = false;
        };

        explicit ImageCompressor(const Payload &pd) : payload(pd)
        {
        }
        ~ImageCompressor() override = default;

        void DoWork() override;
        bool HasSucceeded() const
        {
            return succeeded;
        }
        const std::string &GetError() const
        {
            return error;
        }

    private:
        Payload     payload;
        bool        succeeded = false;
        std::string error;
    };

} // namespace sky::aurora::cook
