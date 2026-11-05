// Single source of the version: the .asi's version resource, the log and the OptiScaler tab.
#pragma once
#define UUB_VERSION_MAJOR 0
#define UUB_VERSION_MINOR 4
#define UUB_VERSION_PATCH 0
#define UUB_STR2(x) #x
#define UUB_STR(x) UUB_STR2(x)
#define UUB_VERSION_STR UUB_STR(UUB_VERSION_MAJOR) "." UUB_STR(UUB_VERSION_MINOR) "." UUB_STR(UUB_VERSION_PATCH)
