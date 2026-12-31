//
// TexComp.ASTC builder module: registers the astc-encoder ASTC encoder with Aurora.Cook.
//

#include <aurora/cook/image/IImageBlockEncoder.h>
#include <framework/interface/IModule.h>
#include <texcomp/astc/AstcBlockEncoder.h>

#include <memory>

namespace sky::texcomp {

    class AstcEncoderModule : public IModule {
    public:
        AstcEncoderModule()           = default;
        ~AstcEncoderModule() override = default;

        bool Init(const StartArguments &args) override
        {
            (void)args;
            auto candidate = CreateAstcBlockEncoder();
            if (!aurora::cook::ImageBlockEncoderRegistry::Get()->Register(aurora::cook::ImageEncode::ASTC, candidate)) {
                return false;
            }
            encoder = std::move(candidate);
            return true;
        }

        void Shutdown() override
        {
            if (encoder) {
                aurora::cook::ImageBlockEncoderRegistry::Get()->Unregister(aurora::cook::ImageEncode::ASTC, encoder);
                encoder.reset();
            }
        }

    private:
        std::shared_ptr<aurora::cook::IImageBlockEncoder> encoder;
    };

} // namespace sky::texcomp
REGISTER_MODULE_TAGGED(sky::texcomp::AstcEncoderModule)
