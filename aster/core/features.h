#pragma once

// Compile-time deployment profiles (docs/code-structure.md).
// Exactly one of ASTER_PROFILE_TINY / EDGE / SERVER should be set via -D.
// If none is set, SERVER is the default (full feature surface).

#if defined(ASTER_PROFILE_TINY) && defined(ASTER_PROFILE_EDGE)
#error "Aster: only one of ASTER_PROFILE_TINY / EDGE / SERVER may be defined"
#endif
#if defined(ASTER_PROFILE_TINY) && defined(ASTER_PROFILE_SERVER)
#error "Aster: only one of ASTER_PROFILE_TINY / EDGE / SERVER may be defined"
#endif
#if defined(ASTER_PROFILE_EDGE) && defined(ASTER_PROFILE_SERVER)
#error "Aster: only one of ASTER_PROFILE_TINY / EDGE / SERVER may be defined"
#endif

#if !defined(ASTER_PROFILE_TINY) && !defined(ASTER_PROFILE_EDGE) && \
    !defined(ASTER_PROFILE_SERVER)
#define ASTER_PROFILE_SERVER 1
#endif

// Feature defaults per profile. -DASTER_ENABLE_*=0 or =1 on the command line of
// the compiler overrides a single one. All files of a program need the same
// values.

#ifndef ASTER_ENABLE_HNSW
#if defined(ASTER_PROFILE_TINY)
#define ASTER_ENABLE_HNSW 0
#else
#define ASTER_ENABLE_HNSW 1
#endif
#endif

#ifndef ASTER_ENABLE_GOSSIP
#if defined(ASTER_PROFILE_TINY)
#define ASTER_ENABLE_GOSSIP 0
#else
#define ASTER_ENABLE_GOSSIP 1
#endif
#endif

// LZ4 and ZSTD for the blocks of SSTables, and ZSTD for columns.
#ifndef ASTER_ENABLE_COMPRESSION
#if defined(ASTER_PROFILE_TINY)
#define ASTER_ENABLE_COMPRESSION 0
#elif defined(ASTER_PROFILE_EDGE)
#define ASTER_ENABLE_COMPRESSION 1
#else
#define ASTER_ENABLE_COMPRESSION 1
#endif
#endif

#ifndef ASTER_ENABLE_PROMETHEUS
#if defined(ASTER_PROFILE_TINY)
#define ASTER_ENABLE_PROMETHEUS 0
#else
#define ASTER_ENABLE_PROMETHEUS 1
#endif
#endif

#ifndef ASTER_ENABLE_REPLICATION
#if defined(ASTER_PROFILE_TINY)
#define ASTER_ENABLE_REPLICATION 0
#else
#define ASTER_ENABLE_REPLICATION 1
#endif
#endif

namespace aster {

enum class Profile {
  kTiny,
  kEdge,
  kServer,
};

inline constexpr Profile ActiveProfile() {
#if defined(ASTER_PROFILE_TINY)
  return Profile::kTiny;
#elif defined(ASTER_PROFILE_EDGE)
  return Profile::kEdge;
#else
  return Profile::kServer;
#endif
}

inline constexpr bool HnswEnabled() { return ASTER_ENABLE_HNSW != 0; }
inline constexpr bool GossipEnabled() { return ASTER_ENABLE_GOSSIP != 0; }
inline constexpr bool CompressionEnabled() {
  return ASTER_ENABLE_COMPRESSION != 0;
}
inline constexpr bool PrometheusEnabled() {
  return ASTER_ENABLE_PROMETHEUS != 0;
}
inline constexpr bool ReplicationEnabled() {
  return ASTER_ENABLE_REPLICATION != 0;
}

}  // namespace aster
