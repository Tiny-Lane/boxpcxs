#pragma once

// Drop-in umbrella header for the Xbox Scarlett UMA upload & RDNA2 detiling subsystem.
// Preserves the full pc_compat UMA upload API while delegating implementation to
// cohesive modular headers under uma_upload/.

#include "uma_upload/uma_upload_memory.h"
#include "uma_upload/uma_upload_layout.h"
#include "uma_upload/uma_upload_detile.h"
#include "uma_upload/uma_upload_uploader.h"
#include "uma_upload/uma_upload_staging.h"
#include "uma_upload/uma_upload_recorder.h"
