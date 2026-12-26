//
// Created on 2026/09/23.
//

#include <vegetation/VegetationRenderAdaptor.h>

namespace sky::vegetation {

    void VegetationRenderFactory::Register(std::shared_ptr<Impl> impl)
    {
        factory = std::move(impl);
    }

    void VegetationRenderFactory::UnRegister()
    {
        factory.reset();
    }

    std::shared_ptr<IVegetationRenderAdaptor> VegetationRenderFactory::CreateAdaptor()
    {
        return factory ? factory->CreateAdaptor() : nullptr;
    }

} // namespace sky::vegetation
