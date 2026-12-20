// AURORA publisher: byte_buffer segment pool gauges (extension version 8). Kept apart from aurora_publish.cpp, whose
// using-directives make ocudu::detail and ocudu::aurora::detail ambiguous.

#include "aurora_state.h"
#include "ocudu/adt/byte_buffer.h"
#include "ocudu/adt/detail/byte_buffer_segment_pool.h"
#include <algorithm>
#include <limits>

// The application (buffer_pool_manager) creates the pool before AURORA starts. In a process that never created it,
// the first call creates it with the default size.
void ocudu::aurora::detail::publish_bufpool(aurora_metrics_ext& x)
{
  static uint64_t central_min = std::numeric_limits<uint64_t>::max();

  auto&          pool    = ocudu::detail::get_default_byte_buffer_segment_pool();
  const uint64_t central = pool.get_central_cache_approx_size();
  central_min            = std::min(central_min, central);

  x.bufpool_capacity_segments          = get_byte_buffer_segment_pool_capacity();
  x.bufpool_free_segments_approx       = get_byte_buffer_segment_pool_current_size_approx();
  x.bufpool_central_cache_segments     = central;
  x.bufpool_central_cache_min_segments = central_min;
}
