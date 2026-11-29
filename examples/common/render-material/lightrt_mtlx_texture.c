// SPDX-License-Identifier: Apache-2.0
// Keep the evaluator's decoder private. The portable viewer core and the
// native image library have their own stb_image implementations.
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
#undef STB_IMAGE_IMPLEMENTATION
#include "texture.c"
