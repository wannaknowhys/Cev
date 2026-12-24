#ifndef CEV_VERSION_H
#define CEV_VERSION_H

/* Single source of truth for compiler & runtime ABI version metadata. */
#define CEV_VERSION_STR "0.1.0-dev"
#define CEV_RT_ABI_VERSION 1u
#define CEV_LLVM_MIN_MAJOR 19u

#ifndef CEV_GIT_SHA
#define CEV_GIT_SHA ""
#endif

#endif
