// SPDX-License-Identifier: GPL-2.0-or-later

#include "package_id.h"  // written by the build

// Read by nothing: a hash of the package's own files (packaging/write_package_id.cmake), so that the module's build id
// differs when only its QML does. The daemon compares that id to tell whether plasmashell runs the
// installed plugin, QML included (daemon/plasma_plugin.cpp).
[[gnu::used]] static const char kPackageId[] = WALLPAPERX_PACKAGE_ID;
