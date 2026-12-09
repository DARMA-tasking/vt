/*
//@HEADER
// *****************************************************************************
//
//                             jacobi2d_boundary.h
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

#if !defined INCLUDED_EXAMPLES_COLLECTION_JACOBI2D_BOUNDARY_H
#define INCLUDED_EXAMPLES_COLLECTION_JACOBI2D_BOUNDARY_H

#include <cstddef>
#include <vector>

namespace jacobi2d {

// Set the tile's physical boundaries to zero and return its neighbor count.
// The row-major tile dimensions include ghost cells.
inline std::size_t initializeBoundary(
  std::vector<double>& values, std::size_t ldx, std::size_t ldy,
  std::size_t tile_x, std::size_t tile_y,
  std::size_t num_tiles_x, std::size_t num_tiles_y
) {
  std::size_t neighbors = 4;

  if (tile_x == 0) {
    for (std::size_t y = 0; y < ldy; ++y) {
      values[y * ldx] = 0.0;
    }
    --neighbors;
  }

  if (tile_y == 0) {
    for (std::size_t x = 0; x < ldx; ++x) {
      values[x] = 0.0;
    }
    --neighbors;
  }

  if (tile_x + 1 == num_tiles_x) {
    for (std::size_t y = 0; y < ldy; ++y) {
      values[ldx - 1 + y * ldx] = 0.0;
    }
    --neighbors;
  }

  if (tile_y + 1 == num_tiles_y) {
    for (std::size_t x = 0; x < ldx; ++x) {
      values[x + (ldy - 1) * ldx] = 0.0;
    }
    --neighbors;
  }

  return neighbors;
}

} // end namespace jacobi2d

#endif /*INCLUDED_EXAMPLES_COLLECTION_JACOBI2D_BOUNDARY_H*/
