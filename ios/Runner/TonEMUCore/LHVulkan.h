//
//  LHVulkan.h
//  Runner
//
//  Created by Kyle on 12/2/26.
//

// LHVulkan.h - Vulkan (MoltenVK) side of the libretro host. Plain C, no Vulkan types in this header,
// so Swift can import it through the bridging header.
#ifndef LHVULKAN_H
#define LHVULKAN_H

#include "LibretroHost.h"

#ifdef __cplusplus
extern "C" {
#endif

/// A fresh hook table backed by its own state. Hand it to lh_set_vk_hooks(); the host frees the state in
/// lh_destroy. Nothing Vulkan is created until a core actually asks for a Vulkan context.
LHVKHooks lhvk_hooks(void);

/// 1 when MoltenVK can create an instance and there is a GPU with a graphics queue. Cached after the
/// first call. Cheap enough to call once per game start.
int lhvk_probe(void);

#ifdef __cplusplus
}
#endif
#endif
