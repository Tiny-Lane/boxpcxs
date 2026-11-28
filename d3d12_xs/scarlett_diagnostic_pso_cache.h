#pragma once

// Umbrella facade for the Scarlett diagnostic PSO cache subsystem.
// Preserves the full legacy pc_compat diagnostic PSO API while delegating
// implementation to cohesive modular headers under pso_cache/.

#include "pso_cache/pso_cache_formats.h"
#include "pso_cache/pso_cache_key.h"
#include "pso_cache/pso_cache_lifetime.h"
#include "pso_cache/pso_cache_shaders.h"
#include "pso_cache/pso_cache_store.h"
#include "pso_cache/pso_cache_trace.h"
