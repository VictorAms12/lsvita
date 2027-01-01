/* libogg's configure-generated types header, written by hand for the Vita
   (ARM32, ILP32): os_types.h includes <ogg/config_types.h> on any platform
   it doesn't name, and the embedded libogg/libvorbis build has no
   configure step. port/vita/CMakeLists.txt puts this folder ahead of
   thirdparty/libogg's include. */
#ifndef __CONFIG_TYPES_H__
#define __CONFIG_TYPES_H__

#include <stdint.h>

typedef int16_t ogg_int16_t;
typedef uint16_t ogg_uint16_t;
typedef int32_t ogg_int32_t;
typedef uint32_t ogg_uint32_t;
typedef int64_t ogg_int64_t;
typedef uint64_t ogg_uint64_t;

#endif
