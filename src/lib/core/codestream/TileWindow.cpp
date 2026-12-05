/*
 *    Copyright (C) 2016-2026 Grok Image Compression Inc.
 *
 *    This source code is free software: you can redistribute it and/or  modify
 *    it under the terms of the GNU Affero General Public License, version 3,
 *    as published by the Free Software Foundation.
 *
 *    This source code is distributed in the hope that it will be useful,
 *    but WITHOUT ANY WARRANTY; without even the implied warranty of
 *    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *    GNU Affero General Public License for more details.
 *
 *    You should have received a copy of the GNU Affero General Public License
 *    along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 */

#include "TileWindow.h"

namespace grk
{

TileWindow::TileWindow() {}

void TileWindow::init(Rect16 allTiles)
{
  assert(!allTiles.empty());
  allTiles_ = allTiles;
  slate(allTiles_);
}
void TileWindow::slate(Rect16 tiles)
{
  assert(!allTiles_.intersection(tiles).empty());
  assert(!tiles.empty());
  slatedTiles_ = tiles;
}
void TileWindow::slate(Point16 tile)
{
  slate(Rect16(tile.x, tile.y, tile.x + 1, tile.y + 1));
}
void TileWindow::slate(uint16_t tile_index)
{
  slate(Point16(tile_index % allTiles_.width(), tile_index / allTiles_.width()));
}

uint16_t TileWindow::index(Point16 tile)
{
  return (uint16_t)(tile.x + tile.y * allTiles_.width());
}

bool TileWindow::isSlated(uint16_t tile_index)
{
  return slatedTiles_.contains((uint16_t)(tile_index % allTiles_.width()),
                               (uint16_t)(tile_index / allTiles_.width()));
}

std::set<uint16_t> TileWindow::getSlatedTiles(void)
{
  std::set<uint16_t> tiles;
  for(uint16_t j = slatedTiles_.y0; j < slatedTiles_.y1; ++j)
  {
    for(uint16_t i = slatedTiles_.x0; i < slatedTiles_.x1; ++i)
      tiles.insert((uint16_t)(i + j * allTiles_.width()));
  }
  return tiles;
}

Rect16 TileWindow::getSlatedTileRect(void)
{
  return slatedTiles_;
}

} // namespace grk
