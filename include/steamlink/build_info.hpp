#pragma once

#ifndef STEAMLINK_BUILD_VERSION
#define STEAMLINK_BUILD_VERSION "Development"
#endif

#ifndef STEAMLINK_SOURCE_REVISION
#define STEAMLINK_SOURCE_REVISION "Unknown"
#endif

#ifndef STEAMLINK_PS4_TITLE_ID
#define STEAMLINK_PS4_TITLE_ID "Unavailable"
#endif

namespace steamlink {
inline constexpr char build_version[] = STEAMLINK_BUILD_VERSION;
inline constexpr char source_revision[] = STEAMLINK_SOURCE_REVISION;
inline constexpr char ps4_title_id[] = STEAMLINK_PS4_TITLE_ID;
}
