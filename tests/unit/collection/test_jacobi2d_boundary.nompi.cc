/*
//@HEADER
// *****************************************************************************
//
//                       test_jacobi2d_boundary.nompi.cc
//                       DARMA/vt => Virtual Transport
//
// Copyright 2019-2024 National Technology & Engineering Solutions of Sandia, LLC
// (NTESS). Under the terms of Contract DE-NA0003525 with NTESS, the U.S.
// Government retains certain rights in this software.
//
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions are met:
//
// * Redistributions of source code must retain the above copyright notice,
//   this list of conditions and the following disclaimer.
//
// * Redistributions in binary form must reproduce the above copyright notice,
//   this list of conditions and the following disclaimer in the documentation
//   and/or other materials provided with the distribution.
//
// * Neither the name of the copyright holder nor the names of its
//   contributors may be used to endorse or promote products derived from this
//   software without specific prior written permission.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
// AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
// IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
// ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE
// LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
// CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
// SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
// INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
// CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
// ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
// POSSIBILITY OF SUCH DAMAGE.
//
// Questions? Contact darma@sandia.gov
//
// *****************************************************************************
//@HEADER
*/

#include "../../../examples/collection/jacobi2d_boundary.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <numeric>
#include <vector>

namespace {

void checkBoundaries(
  std::size_t ldx, std::size_t ldy,
  std::size_t num_tiles_x, std::size_t num_tiles_y
) {
  auto const tile_size = ldx * ldy;
  auto const max_extent = std::max(ldx, ldy);

  for (std::size_t tile_y = 0; tile_y < num_tiles_y; ++tile_y) {
    for (std::size_t tile_x = 0; tile_x < num_tiles_x; ++tile_x) {
      SCOPED_TRACE(
        ::testing::Message() << "tile (" << tile_x << ", " << tile_y << ")"
      );

      // Guard cells catch writes beyond the tile caused by a swapped stride.
      std::vector<double> values(max_extent * max_extent);
      std::iota(values.begin(), values.end(), 1.0);
      auto const initial_values = values;

      auto const neighbors = jacobi2d::initializeBoundary(
        values, ldx, ldy, tile_x, tile_y, num_tiles_x, num_tiles_y
      );
      std::size_t const expected_neighbors =
        (tile_x > 0) + (tile_x + 1 < num_tiles_x) +
        (tile_y > 0) + (tile_y + 1 < num_tiles_y);
      EXPECT_EQ(neighbors, expected_neighbors);

      for (std::size_t y = 0; y < ldy; ++y) {
        for (std::size_t x = 0; x < ldx; ++x) {
          auto const physical_boundary =
            (tile_x == 0 && x == 0) ||
            (tile_y == 0 && y == 0) ||
            (tile_x + 1 == num_tiles_x && x + 1 == ldx) ||
            (tile_y + 1 == num_tiles_y && y + 1 == ldy);
          auto const cell = y * ldx + x;
          EXPECT_EQ(values[cell], physical_boundary ? 0.0 : initial_values[cell])
            << "cell (" << x << ", " << y << ")";
        }
      }

      for (std::size_t cell = tile_size; cell < values.size(); ++cell) {
        EXPECT_EQ(values[cell], initial_values[cell]) << "guard cell " << cell;
      }
    }
  }
}

TEST(TestJacobi2DBoundary, wide_tiles) {
  checkBoundaries(7, 4, 3, 3);
}

TEST(TestJacobi2DBoundary, tall_tiles) {
  checkBoundaries(4, 7, 3, 3);
}

TEST(TestJacobi2DBoundary, single_tile) {
  checkBoundaries(7, 4, 1, 1);
}

} // end anonymous namespace
