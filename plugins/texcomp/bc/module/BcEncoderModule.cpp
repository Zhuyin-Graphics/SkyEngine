//
// TexComp.BC builder module: registers the bc7enc_rdo BC7 encoder with Aurora.Cook.
//

#include <aurora/cook/image/IImageBlockEncoder.h>
#include <framework/interface/IModule.h>
#include <texcomp/bc/BcBlockEncoder.h>

#include <memory>

namespace sky::texcomp {

    class BcEncoderModule : public IModule {
    public:
        BcEncoderModule()           = default;
        ~BcEncoderModule() override = default;

        bool Init(const StartArguments &args) override
        {
            (void)args;
            auto candidate = CreateBcBlockEncoder();
            if (!aurora::cook::ImageBlockEncoderRegistry::Get()->Register(aurora::cook::ImageEncode::BC7, candidate)) {
                return false;
            }
            encoder = std::move(candidate);
            return true;
        }

        void Shutdown() override
        {
            if (encoder) {
                aurora::cook::ImageBlockEncoderRegistry::Get()->Unregister(aurora::cook::ImageEncode::BC7, encoder);
                encoder.reset();
            }
        }

    private:
        std::shared_ptr<aurora::cook::IImageBlockEncoder> encoder;
    };

} // namespace sky::texcomp
REGISTER_MODULE_TAGGED(sky::texcomp::BcEncoderModule)
