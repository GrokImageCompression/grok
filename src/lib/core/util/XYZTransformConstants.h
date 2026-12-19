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

#pragma once

// grok's CPU transform and grok-gpu-plugin's CUDA and Metal kernels each
// include a copy of this file, and the copies must stay identical so the
// device output matches the CPU output sample for sample

// SMPTE 428-1 maps 48 cd/m² peak white to 52.37 in the X'Y'Z' encoding range
#define XYZ_DCI_COEFFICIENT (48.0f / 52.37f)
// linear Rec.709 RGB to CIE XYZ (D65), scaled by XYZ_DCI_COEFFICIENT
#define XYZ_M00 (0.4124564f * XYZ_DCI_COEFFICIENT)
#define XYZ_M01 (0.3575761f * XYZ_DCI_COEFFICIENT)
#define XYZ_M02 (0.1804375f * XYZ_DCI_COEFFICIENT)
#define XYZ_M10 (0.2126729f * XYZ_DCI_COEFFICIENT)
#define XYZ_M11 (0.7151522f * XYZ_DCI_COEFFICIENT)
#define XYZ_M12 (0.0721750f * XYZ_DCI_COEFFICIENT)
#define XYZ_M20 (0.0193339f * XYZ_DCI_COEFFICIENT)
#define XYZ_M21 (0.1191920f * XYZ_DCI_COEFFICIENT)
#define XYZ_M22 (0.9503041f * XYZ_DCI_COEFFICIENT)
// SMPTE 428-1 X'Y'Z' encoding gamma
#define XYZ_DCDM_GAMMA 2.6f
