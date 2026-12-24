/// renderer.h
///
/// Copyright 2023 Henry Kroll III <nospam@thenerdshow.com>
///
/// This program is free software; you can redistribute it and/or modify
/// it under the terms of the GNU General Public License as published by
/// the Free Software Foundation; either version 2 of the License, or
/// (at your option) any later version.
///
/// This program is distributed in the hope that it will be useful,
/// but WITHOUT ANY WARRANTY; without even the implied warranty of
/// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
/// GNU General Public License for more details.
///
/// You should have received a copy of the GNU General Public License
/// along with this program; if not, write to the Free Software
/// Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston,
/// MA 02110-1301, USA.
///
/// Mesh renderer shared by the command-line tool and the Windows shell
/// extension. It draws the 3MF build items into a BGRA pixel buffer so the
/// caller can turn it into whatever its platform needs (a Cairo surface on
/// Linux, a DIB section for an HBITMAP on Windows). Everything here lives
/// in the threemf::render namespace so the two sources can also be built
/// together.

#ifndef THREEMF_RENDERER_H
#define THREEMF_RENDERER_H

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <utility>
#include <vector>
#include <zlib.h>
#if defined(THREEMF_USE_DYNAMIC_BINDING) || defined(_WIN32)
// The shell extension loads lib3mf.dll by absolute path (see
// ThumbnailProvider.cpp), and the Windows CLI links the import library, so
// both use the dynamic binding there.
#include <lib3mf_dynamic.hpp>
#else
#include <lib3mf_implicit.hpp>
#endif

namespace threemf {
namespace render {

struct Vertex {
  double x, y, z;
};

struct Face {
  Vertex v[3];
  double r, g, b;
  double uv[3][2] = {{0, 0}, {0, 0}, {0, 0}};
  bool hasUV = false;
  int textureIndex = -1;
  double vc[3][3] = {{0, 0, 0}, {0, 0, 0}, {0, 0, 0}};
  bool hasVertexColor = false;
  bool unlit = false;
};

/// A decoded texture image, RGBA, row-major, top row first.
struct Texture {
  int width = 0;
  int height = 0;
  std::vector<uint8_t> pixels;
};

/// Minimal PNG decoder: 8-bit RGB/RGBA and palette images, non-interlaced.
/// Uses zlib (already a project dependency) for IDAT decompression.
inline bool decodePNG(const uint8_t *data, size_t length, Texture &out) {
  if (length < 8 + 12 + 12)
    return false;
  static const uint8_t signature[8] = {137, 80, 78, 71, 13, 10, 26, 10};
  if (std::memcmp(data, signature, 8) != 0)
    return false;

  size_t offset = 8;
  int width = 0, height = 0, bitDepth = 0, colorType = 0;
  std::vector<uint8_t> palette;
  std::vector<uint8_t> transparency;
  std::vector<uint8_t> idat;

  while (offset + 12 <= length) {
    uint32_t chunkLength = 0;
    std::memcpy(&chunkLength, data + offset, 4);
    chunkLength = ((chunkLength & 0xFF) << 24) | ((chunkLength & 0xFF00) << 8) |
                  ((chunkLength >> 8) & 0xFF00) | ((chunkLength >> 24) & 0xFF);
    const char *chunkType = reinterpret_cast<const char *>(data + offset + 4);
    const uint8_t *chunkData = data + offset + 8;
    if (offset + 12 + chunkLength > length)
      return false;

    if (std::memcmp(chunkType, "IHDR", 4) == 0) {
      if (chunkLength < 13)
        return false;
      width = (chunkData[0] << 24) | (chunkData[1] << 16) |
              (chunkData[2] << 8) | chunkData[3];
      height = (chunkData[4] << 24) | (chunkData[5] << 16) |
               (chunkData[6] << 8) | chunkData[7];
      bitDepth = chunkData[8];
      colorType = chunkData[9];
      if (bitDepth != 8 || chunkData[10] != 0 || chunkData[11] != 0 ||
          chunkData[12] != 0)
        return false;
    } else if (std::memcmp(chunkType, "PLTE", 4) == 0) {
      palette.assign(chunkData, chunkData + chunkLength);
    } else if (std::memcmp(chunkType, "IDAT", 4) == 0) {
      idat.insert(idat.end(), chunkData, chunkData + chunkLength);
    } else if (std::memcmp(chunkType, "tRNS", 4) == 0) {
      transparency.assign(chunkData, chunkData + chunkLength);
    } else if (std::memcmp(chunkType, "IEND", 4) == 0) {
      break;
    }
    offset += 12 + chunkLength;
  }

  if (width <= 0 || height <= 0 || idat.empty())
    return false;

  // Decompress IDAT with zlib.
  uLongf decompressedSize = static_cast<uLongf>(idat.size()) * 16;
  std::vector<uint8_t> decompressed(decompressedSize);
  int ret =
      uncompress(decompressed.data(), &decompressedSize, idat.data(),
                 static_cast<uLong>(idat.size()));
  if (ret == Z_BUF_ERROR) {
    decompressedSize = static_cast<uLongf>(idat.size()) * 64;
    decompressed.resize(decompressedSize);
    ret = uncompress(decompressed.data(), &decompressedSize, idat.data(),
                     static_cast<uLong>(idat.size()));
  }
  if (ret != Z_OK)
    return false;
  decompressed.resize(static_cast<size_t>(decompressedSize));

  int bytesPerPixel = 0;
  if (colorType == 2)
    bytesPerPixel = 3;   // RGB
  else if (colorType == 6)
    bytesPerPixel = 4;   // RGBA
  else if (colorType == 3)
    bytesPerPixel = 1;   // palette
  else
    return false;

  size_t stride = static_cast<size_t>(width) * bytesPerPixel;
  std::vector<uint8_t> unfiltered(static_cast<size_t>(height) * stride, 0);
  std::vector<uint8_t> prevRow(stride, 0);
  size_t src = 0;
  for (int y = 0; y < height; ++y) {
    if (src >= decompressed.size())
      return false;
    uint8_t filter = decompressed[src++];
    uint8_t *row = &unfiltered[static_cast<size_t>(y) * stride];
    const uint8_t *bytes = &decompressed[src];
    src += stride;
    const uint8_t *above = prevRow.data();
    for (size_t i = 0; i < stride; ++i) {
      const uint8_t a = (i >= static_cast<size_t>(bytesPerPixel))
                            ? row[i - bytesPerPixel]
                            : 0;
      const uint8_t b = above[i];
      const uint8_t c = (i >= static_cast<size_t>(bytesPerPixel))
                            ? above[i - bytesPerPixel]
                            : 0;
      const uint8_t value = bytes[i];
      switch (filter) {
      case 0:
        row[i] = value;
        break;
      case 1:
        row[i] = static_cast<uint8_t>(value + a);
        break;
      case 2:
        row[i] = static_cast<uint8_t>(value + b);
        break;
      case 3:
        row[i] = static_cast<uint8_t>(value + (a + b) / 2);
        break;
      case 4: {
        int p = static_cast<int>(a) + static_cast<int>(b) - static_cast<int>(c);
        int pa = std::abs(p - static_cast<int>(a));
        int pb = std::abs(p - static_cast<int>(b));
        int pc = std::abs(p - static_cast<int>(c));
        uint8_t pred =
            (pa <= pb && pa <= pc) ? a : (pb <= pc ? b : c);
        row[i] = static_cast<uint8_t>(value + pred);
        break;
      }
      default:
        return false;
      }
    }
    prevRow.assign(row, row + stride);
  }

  out.width = width;
  out.height = height;
  out.pixels.resize(static_cast<size_t>(width) * height * 4, 0);
  for (int y = 0; y < height; ++y) {
    const uint8_t *row = &unfiltered[static_cast<size_t>(y) * stride];
    uint8_t *dst = &out.pixels[static_cast<size_t>(y) * width * 4];
    if (colorType == 2) {
      for (int x = 0; x < width; ++x) {
        dst[0] = row[0];
        dst[1] = row[1];
        dst[2] = row[2];
        dst[3] = 255;
        row += 3;
        dst += 4;
      }
    } else if (colorType == 6) {
      std::memcpy(dst, row, static_cast<size_t>(width) * 4);
    } else if (colorType == 3) {
      for (int x = 0; x < width; ++x) {
        uint8_t idx = row[x];
        size_t palOffset = static_cast<size_t>(idx) * 3;
        if (palOffset + 2 < palette.size()) {
          dst[0] = palette[palOffset];
          dst[1] = palette[palOffset + 1];
          dst[2] = palette[palOffset + 2];
        }
        size_t trnsOffset = static_cast<size_t>(idx);
        dst[3] = (trnsOffset < transparency.size()) ? transparency[trnsOffset]
                                                    : 255;
        dst += 4;
      }
    }
  }
  return true;
}

/// Row-major affine transform. Lib3MF stores sTransform as 4x3 (the last
/// column is implicit), which does not map cleanly onto C arrays, so copy
/// it out once and compose in this form.
struct Affine {
  double m[4][4] = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}};
};

inline Affine toAffine(const Lib3MF::sTransform &t) {
  Affine a;
  for (int r = 0; r < 4; ++r)
    for (int c = 0; c < 3; ++c)
      a.m[r][c] = t.m_Fields[r][c];
  return a;
}

inline Affine multiply(const Affine &lhs, const Affine &rhs) {
  Affine out;
  for (int r = 0; r < 4; ++r)
    for (int c = 0; c < 4; ++c) {
      double sum = 0;
      for (int k = 0; k < 4; ++k)
        sum += lhs.m[r][k] * rhs.m[k][c];
      out.m[r][c] = sum;
    }
  return out;
}

inline void setFaceColor(Face &face, const Lib3MF::sColor &color) {
  face.r = color.m_Red / 255.0;
  face.g = color.m_Green / 255.0;
  face.b = color.m_Blue / 255.0;
}

/// Flatten a build item into world-space triangle soup, composing component
/// transforms along the way.
inline void collectFaces(Lib3MF::PModel model, Lib3MF::PObject object,
                         const Affine &xform, std::vector<Face> &faces,
                         int depth = 0) {
  if (!object || depth > 8)
    return;
  if (object->IsComponentsObject()) {
    // RTTI is unreliable for these wrappers (and absent in the dynamic
    // binding), so cast unconditionally after the type check.
    auto components =
        std::static_pointer_cast<Lib3MF::CComponentsObject>(object);
    if (!components)
      return;
    for (Lib3MF_uint32 i = 0; i < components->GetComponentCount(); ++i) {
      auto component = components->GetComponent(i);
      if (!component)
        continue;
      Affine child = component->HasTransform()
                         ? toAffine(component->GetTransform())
                         : Affine{};
      Lib3MF::PObject resource = component->GetObjectResource();
      if (!resource)
        continue;
      collectFaces(model, resource, multiply(xform, child), faces, depth + 1);
    }
    return;
  }
  if (!object->IsMeshObject())
    return;
  auto mesh = std::static_pointer_cast<Lib3MF::CMeshObject>(object);
  if (!mesh)
    return;
  std::vector<Lib3MF::sPosition> vertices;
  std::vector<Lib3MF::sTriangle> triangles;
  std::vector<Lib3MF::sTriangleProperties> properties;
  try {
    mesh->GetVertices(vertices);
    mesh->GetTriangleIndices(triangles);
    mesh->GetAllTriangleProperties(properties);
  } catch (std::exception &) {
    return;
  }
  Lib3MF_uint32 objectResourceID = 0, objectPropertyID = 0;
  bool hasObjectColor =
      mesh->GetObjectLevelProperty(objectResourceID, objectPropertyID);
  std::vector<Lib3MF::sColor> triangleColor(triangles.size());
  std::vector<bool> triangleHasColor(triangles.size(), false);
  for (size_t i = 0; i < triangles.size(); ++i) {
    Lib3MF_uint32 resourceID = 0, propertyID = 0;
    if (i < properties.size()) {
      resourceID = properties[i].m_ResourceID;
      propertyID = properties[i].m_PropertyIDs[0];
    }
    if (propertyID == 0 && hasObjectColor) {
      resourceID = objectResourceID;
      propertyID = objectPropertyID;
    }
    if (propertyID == 0)
      continue;
    try {
      if (Lib3MF::PColorGroup colors = model->GetColorGroupByID(resourceID)) {
        triangleColor[i] = colors->GetColor(propertyID);
        triangleHasColor[i] = true;
      } else if (Lib3MF::PBaseMaterialGroup materials =
                     model->GetBaseMaterialGroupByID(resourceID)) {
        triangleColor[i] = materials->GetDisplayColor(propertyID);
        triangleHasColor[i] = true;
      }
    } catch (std::exception &) {
    }
  }
  std::vector<Vertex> transformed(vertices.size());
  for (size_t i = 0; i < vertices.size(); ++i) {
    const float *p = vertices[i].m_Coordinates;
    double in[3] = {p[0], p[1], p[2]};
    Vertex &v = transformed[i];
    v.x = in[0] * xform.m[0][0] + in[1] * xform.m[1][0] + in[2] * xform.m[2][0] +
          xform.m[3][0];
    v.y = in[0] * xform.m[0][1] + in[1] * xform.m[1][1] + in[2] * xform.m[2][1] +
          xform.m[3][1];
    v.z = in[0] * xform.m[0][2] + in[1] * xform.m[1][2] + in[2] * xform.m[2][2] +
          xform.m[3][2];
  }
  for (size_t n = 0; n < triangles.size(); ++n) {
    const auto &t = triangles[n];
    Face f;
    bool valid = true;
    for (int i = 0; i < 3; ++i) {
      if (t.m_Indices[i] >= transformed.size()) {
        valid = false;
        break;
      }
      f.v[i] = transformed[t.m_Indices[i]];
    }
    if (valid) {
      f.r = f.g = f.b = -1; // unset: fall back to normal shading
      if (triangleHasColor[n])
        setFaceColor(f, triangleColor[n]);
      faces.push_back(f);
    }
  }
}

/// Lambert shade for a world-space triangle: surfaces facing the light
/// direction (unit vector, pointing towards the light) are brightest.
inline double shadeForNormal(const Vertex &a, const Vertex &b, const Vertex &c,
                             const double light[3]) {
  double ux = b.x - a.x, uy = b.y - a.y, uz = b.z - a.z;
  double vx = c.x - a.x, vy = c.y - a.y, vz = c.z - a.z;
  double nx = uy * vz - uz * vy;
  double ny = uz * vx - ux * vz;
  double nz = ux * vy - uy * vx;
  double len = std::sqrt(nx * nx + ny * ny + nz * nz);
  if (len > 0) {
    nx /= len;
    ny /= len;
    nz /= len;
  }
  double lambert = std::max(0.0, nx * light[0] + ny * light[1] + nz * light[2]);
  return 0.18 + 0.82 * lambert;
}

struct ScreenVertex {
  double x, y;
};

struct Projected {
  ScreenVertex v[3];
  const Face *face;
  double depth;
};

/// Optional colours for rendered images. ``foreground`` paints triangles that
/// carry no material colour (all STL and glTF meshes); ``background`` is
/// composited behind the model, or left transparent when unset. With
/// ``shadeForeground`` set, the foreground colour is the pre-shaded surface
/// colour: its hue is kept exactly as given and only the brightness varies
/// with the triangle normal, so the model keeps its shape without every
/// triangle taking one flat shade.
struct RenderColors {
  const uint8_t *foreground = nullptr;
  const uint8_t *background = nullptr;
  bool shadeForeground = false;
};

/// Camera aim in degrees, absolute rather than relative to a default view.
/// ``x`` rolls the picture, ``y`` is the elevation with 0 looking at the
/// model head-on and 90 looking straight down, and ``z`` swings the camera
/// about the vertical axis, 0 facing the model's front and +35 (the default)
/// the view the renderer has always used, 30 degrees up and to the right.
struct ViewRotation {
  double x = 0.0;
  double y = 30.0;
  double z = 35.0;
};

/// Collect the triangles of one mesh object that ``objectID`` names.
inline void collectObject(Lib3MF::PModel model, Lib3MF_uint32 objectID,
                          const Affine &xform, std::vector<Face> &faces,
                          int depth = 0) {
  if (depth > 8)
    return;
  Lib3MF::PObject object;
  try {
    Lib3MF::PObjectIterator objects = model->GetObjects();
    while (objects->MoveNext()) {
      Lib3MF::PObject candidate = objects->GetCurrentObject();
      if (candidate && candidate->GetUniqueResourceID() == objectID) {
        object = candidate;
        break;
      }
    }
  } catch (std::exception &) {
    return;
  }
  if (!object)
    return;
  collectFaces(model, object, xform, faces);
}

/// Reads an STL file (binary or ASCII, detected by size) into flat-shaded
/// triangle soup. STL carries no colors, so ``Face::r`` stays -1 and the
/// triangles get normal shading.
inline bool readSTL(const std::string &filename, std::vector<Face> &faces) {
  FILE *file = std::fopen(filename.c_str(), "rb");
  if (!file)
    return false;
  std::vector<uint8_t> data;
  uint8_t chunk[65536];
  size_t got;
  while ((got = std::fread(chunk, 1, sizeof(chunk), file)) > 0)
    data.insert(data.end(), chunk, chunk + got);
  std::fclose(file);
  if (data.empty())
    return false;

  // ``vertices`` points at nine floats: the three corners of one triangle.
  const auto addFacet = [&faces](const float *vertices) {
    Face f;
    for (int i = 0; i < 3; ++i) {
      f.v[i].x = vertices[i * 3];
      f.v[i].y = vertices[i * 3 + 1];
      f.v[i].z = vertices[i * 3 + 2];
    }
    f.r = f.g = f.b = -1; // unset: fall back to normal shading
    faces.push_back(f);
  };

  // Binary STL: 84-byte header, then a uint32 triangle count and 50 bytes
  // per triangle: normal (3 floats), three vertices (9 floats) and a 2-byte
  // attribute count. The size check is what distinguishes it from ASCII,
  // since some writers start the header with the word "solid" too.
  uint32_t triangleCount = 0;
  if (data.size() >= 84)
    std::memcpy(&triangleCount, data.data() + 80, sizeof(triangleCount));
  if (triangleCount > 0 &&
      data.size() == 84 + static_cast<size_t>(triangleCount) * 50) {
    const uint8_t *record = data.data() + 84;
    for (uint32_t n = 0; n < triangleCount; ++n, record += 50) {
      float values[12];
      std::memcpy(values, record, sizeof(values));
      addFacet(values + 3);
    }
    return !faces.empty();
  }

  // ASCII STL: "facet normal ... outer loop vertex x y z (x3) endloop
  // endfacet". Only the vertex lines hold geometry; the normal is ignored
  // because the renderer recomputes it. Each facet ends at its "endfacet".
  const std::string text(reinterpret_cast<const char *>(data.data()), data.size());
  const size_t first = text.find_first_not_of(" \t\r\n");
  if (first == std::string::npos || text.compare(first, 5, "solid") != 0)
    return false;
  float values[9];
  int count = 0;
  const auto flushFacet = [&]() {
    if (count == 9)
      addFacet(values);
    count = 0;
  };
  const char *p = text.data();
  const char *end = p + text.size();
  while (p < end) {
    while (p < end && std::isspace(static_cast<unsigned char>(*p)))
      ++p;
    const char *word = p;
    while (p < end && !std::isspace(static_cast<unsigned char>(*p)))
      ++p;
    const std::string keyword(word, static_cast<size_t>(p - word));
    if (keyword == "vertex") {
      for (int i = 0; i < 3 && p < end; ++i) {
        char *next = nullptr;
        const double value = std::strtod(p, &next);
        if (next == p)
          break;
        p = next;
        if (count < 9)
          values[count++] = static_cast<float>(value);
      }
    } else if (keyword == "endfacet") {
      flushFacet();
    }
  }
  flushFacet();
  return !faces.empty();
}

/// Renders already-flattened triangle soup into an RGBA pixel buffer; this
/// is the shared tail of renderToRGBA and renderSTLToRGBA. The buffer is
/// row-major, top row first. The background is transparent, or the requested
/// colour; triangle edges are blended against it. Triangles without a
/// material colour use the requested foreground colour when given.
inline bool renderFacesToRGBA(const std::vector<Face> &faces, int size,
                              std::vector<uint8_t> &pixels,
                              const RenderColors &colors = RenderColors(),
                              const ViewRotation &rotation = ViewRotation(),
                              bool centerInView = false,
                              const double *fitBounds = nullptr,
                              const std::vector<Texture> *textures = nullptr) {
  if (size <= 0 || faces.empty())
    return false;

  // The aim is absolute: ``z`` is the camera's yaw about the plate's
  // vertical axis, 0 facing the model's front, and ``y`` its elevation above
  // the plate, 0 head-on and 90 straight overhead. Unless it sits exactly
  // overhead, the camera keeps world +Z upright on screen, so a turned view
  // never tips sideways. ``x`` then rolls that picture.
  const double pi = 3.14159265358979323846;
  const double pi180 = pi / 180.0;
  const double yaw = rotation.z * pi180;
  const double elevation = rotation.y * pi180;
  const double cy = std::cos(yaw), sy = std::sin(yaw);
  const double cp = std::cos(elevation), sp = std::sin(elevation);
  // "back" points from the model towards the camera; "right" and "up" are
  // the screen axes, with "up" as close to world +Z as possible.
  const double right[3] = {-sy, cy, 0};
  const double up[3] = {-cy * sp, -sy * sp, cp};
  const double back[3] = {cy * cp, sy * cp, sp};
  const double roll = rotation.x * pi180;
  const double cr = std::cos(roll), sr = std::sin(roll);
  // Roll about the line of sight turns the screen axes, not the model.
  const double rolledRight[3] = {right[0] * cr + up[0] * sr,
                                 right[1] * cr + up[1] * sr,
                                 right[2] * cr + up[2] * sr};
  const double rolledUp[3] = {up[0] * cr - right[0] * sr,
                              up[1] * cr - right[1] * sr,
                              up[2] * cr - right[2] * sr};

  double minCorner[3] = {std::numeric_limits<double>::max(),
                         std::numeric_limits<double>::max(),
                         std::numeric_limits<double>::max()};
  double maxCorner[3] = {-minCorner[0], -minCorner[1], -minCorner[2]};
  double minView[3] = {std::numeric_limits<double>::max(),
                       std::numeric_limits<double>::max(),
                       std::numeric_limits<double>::max()};
  double maxView[3] = {-minView[0], -minView[1], -minView[2]};
  for (const auto &f : faces)
    for (const auto &v : f.v) {
      const double p[3] = {v.x, v.y, v.z};
      for (int i = 0; i < 3; ++i) {
        minCorner[i] = std::min(minCorner[i], p[i]);
        maxCorner[i] = std::max(maxCorner[i], p[i]);
      }
      const double projected[3] = {
          p[0] * rolledRight[0] + p[1] * rolledRight[1] + p[2] * rolledRight[2],
          p[0] * rolledUp[0] + p[1] * rolledUp[1] + p[2] * rolledUp[2],
          p[0] * back[0] + p[1] * back[1] + p[2] * back[2]};
      for (int i = 0; i < 3; ++i) {
        minView[i] = std::min(minView[i], projected[i]);
        maxView[i] = std::max(maxView[i], projected[i]);
      }
    }
  if (centerInView && fitBounds) {
    minView[0] = fitBounds[0];
    minView[1] = fitBounds[1];
    maxView[0] = fitBounds[3];
    maxView[1] = fitBounds[4];
  }
  if (maxCorner[0] <= minCorner[0] && maxCorner[1] <= minCorner[1] &&
      maxCorner[2] <= minCorner[2])
    return false;
  double center[3], radius = 0;
  double viewCenter[3] = {};
  if (centerInView) {
    viewCenter[0] = (minView[0] + maxView[0]) / 2;
    viewCenter[1] = (minView[1] + maxView[1]) / 2;
    viewCenter[2] = (minView[2] + maxView[2]) / 2;
    for (int i = 0; i < 3; ++i)
      center[i] = rolledRight[i] * viewCenter[0] +
                  rolledUp[i] * viewCenter[1] + back[i] * viewCenter[2];
  } else {
    for (int i = 0; i < 3; ++i)
      center[i] = (minCorner[i] + maxCorner[i]) / 2;
  }
  for (const auto &f : faces)
    for (const auto &v : f.v) {
      double dx = v.x - center[0], dy = v.y - center[1], dz = v.z - center[2];
      radius = std::max(radius, std::sqrt(dx * dx + dy * dy + dz * dz));
    }

  // Light from the upper left of the camera frame, rolled with it.
  const double light[3] = {-rolledRight[0] + rolledUp[0] + back[0],
                           -rolledRight[1] + rolledUp[1] + back[1],
                           -rolledRight[2] + rolledUp[2] + back[2]};
  const double lightLength =
      std::sqrt(light[0] * light[0] + light[1] * light[1] + light[2] * light[2]);
  const double lightUnit[3] = {light[0] / lightLength, light[1] / lightLength,
                               light[2] / lightLength};

  // The normal view fits a bounding sphere. Rearranged parts use an
  // orthographic fit to the packed camera-space bounds instead.
  const double fov = 30.0 * pi / 180.0;
  const double focal = 0.5 * size / std::tan(fov / 2);
  double cameraDistance = radius / std::sin(fov / 2);
  double orthographicScale = 0;
  if (centerInView) {
    const double halfRight =
        std::max(viewCenter[0] - minView[0], maxView[0] - viewCenter[0]);
    const double halfUp =
        std::max(viewCenter[1] - minView[1], maxView[1] - viewCenter[1]);
    const double frameHalf = size * 0.495;
    const double halfBack =
        std::max(viewCenter[2] - minView[2], maxView[2] - viewCenter[2]);
    const double viewRadius = std::max(halfRight, halfUp);
    orthographicScale = viewRadius > 0 ? frameHalf / viewRadius : 1;
    cameraDistance = halfBack + std::max(radius, 1.0);
  }
  const double cameraX = center[0] + back[0] * cameraDistance;
  const double cameraY = center[1] + back[1] * cameraDistance;
  const double cameraZ = center[2] + back[2] * cameraDistance;

  std::vector<Projected> projected;
  projected.reserve(faces.size());
  for (const auto &f : faces) {
    Projected p;
    p.face = &f;
    p.depth = 0;
    bool visible = true;
    for (int i = 0; i < 3; ++i) {
      const double in[3] = {f.v[i].x - cameraX, f.v[i].y - cameraY,
                            f.v[i].z - cameraZ};
      const double x = in[0] * rolledRight[0] + in[1] * rolledRight[1] +
                       in[2] * rolledRight[2];
      const double y = in[0] * rolledUp[0] + in[1] * rolledUp[1] +
                       in[2] * rolledUp[2];
      // Distance in front of the camera along the view axis.
      const double depth = -(in[0] * back[0] + in[1] * back[1] + in[2] * back[2]);
      if (depth <= 1e-6) {
        visible = false;
        break;
      }
      if (centerInView) {
        p.v[i].x = size / 2.0 + orthographicScale * x;
        p.v[i].y = size / 2.0 - orthographicScale * y;
      } else {
        p.v[i].x = size / 2.0 + focal * x / depth;
        p.v[i].y = size / 2.0 - focal * y / depth;
      }
      p.depth += depth / 3.0;
    }
    if (visible)
      projected.push_back(p);
  }
  // Painter's algorithm: farthest triangles first.
  std::stable_sort(projected.begin(), projected.end(),
                   [](const Projected &a, const Projected &b) {
                     return a.depth > b.depth;
                   });

  const size_t stride = static_cast<size_t>(size) * 4;
  // R, G, B and coverage kept per pixel, premultiplied by coverage so that
  // triangles can be composited over the transparent background.
  std::vector<double> buffer(static_cast<size_t>(size) * size * 4, 0.0);

  // Rasterize one screen-space triangle with 4x4 supersampled coverage.
  const int subSamples = 4;
  for (const auto &p : projected) {
    const Face &f = *p.face;
    const Texture *tex = nullptr;
    if (f.textureIndex >= 0 && textures &&
        static_cast<size_t>(f.textureIndex) < textures->size())
      tex = &(*textures)[static_cast<size_t>(f.textureIndex)];
    double r = f.r, g = f.g, b = f.b;
    const bool hasBaseColor = (r >= 0);
    if (r < 0 && !f.unlit) {
      if (colors.foreground) {
        const double level = shadeForNormal(f.v[0], f.v[1], f.v[2], lightUnit);
        // Pre-shaded: the requested colour is taken as the surface colour
        // and only its brightness varies with the Lambert term, so faces
        // keep the hue instead of every triangle getting one flat shade.
        // Unshaded foregrounds (the default) stay exactly as requested.
        const double brightness =
            colors.shadeForeground ? 0.55 + 0.45 * level : 1.0;
        r = colors.foreground[0] / 255.0 * brightness;
        g = colors.foreground[1] / 255.0 * brightness;
        b = colors.foreground[2] / 255.0 * brightness;
      } else {
        const double shade = std::min(1.0, 1.2 * shadeForNormal(f.v[0], f.v[1], f.v[2], lightUnit));
        r = 0.62 * shade;
        g = 0.70 * shade;
        b = 0.82 * shade;
      }
    }
    double minX = std::min({p.v[0].x, p.v[1].x, p.v[2].x});
    double maxX = std::max({p.v[0].x, p.v[1].x, p.v[2].x});
    double minY = std::min({p.v[0].y, p.v[1].y, p.v[2].y});
    double maxY = std::max({p.v[0].y, p.v[1].y, p.v[2].y});
    int x0 = static_cast<int>(std::floor(minX));
    int x1 = static_cast<int>(std::ceil(maxX));
    int y0 = static_cast<int>(std::floor(minY));
    int y1 = static_cast<int>(std::ceil(maxY));
    x0 = std::max(x0, 0);
    y0 = std::max(y0, 0);
    x1 = std::min(x1, size - 1);
    y1 = std::min(y1, size - 1);
    const double area = (p.v[1].x - p.v[0].x) * (p.v[2].y - p.v[0].y) -
                        (p.v[2].x - p.v[0].x) * (p.v[1].y - p.v[0].y);
    if (std::fabs(area) < 1e-12)
      continue;
    for (int y = y0; y <= y1; ++y) {
      for (int x = x0; x <= x1; ++x) {
        int covered = 0;
        double w0 = 0, w1 = 0, w2 = 0;
        for (int sy = 0; sy < subSamples; ++sy) {
          for (int sx = 0; sx < subSamples; ++sx) {
            const double px = x + (sx + 0.5) / subSamples;
            const double py = y + (sy + 0.5) / subSamples;
            const double s0 = ((p.v[1].x - px) * (p.v[2].y - py) -
                               (p.v[2].x - px) * (p.v[1].y - py)) / area;
            const double s1 = ((p.v[2].x - px) * (p.v[0].y - py) -
                               (p.v[0].x - px) * (p.v[2].y - py)) / area;
            const double s2 = 1.0 - s0 - s1;
            if (s0 >= 0 && s1 >= 0 && s2 >= 0) {
              ++covered;
              w0 += s0;
              w1 += s1;
              w2 += s2;
            }
          }
        }
        if (!covered)
          continue;
        w0 /= covered;
        w1 /= covered;
        w2 /= covered;
        const double alpha = static_cast<double>(covered) / (subSamples * subSamples);
        const size_t offset = static_cast<size_t>(y) * static_cast<size_t>(size) * 4 +
                              static_cast<size_t>(x) * 4;
        double pixelR = r, pixelG = g, pixelB = b;
        if (f.hasVertexColor) {
          pixelR = w0 * f.vc[0][0] + w1 * f.vc[1][0] + w2 * f.vc[2][0];
          pixelG = w0 * f.vc[0][1] + w1 * f.vc[1][1] + w2 * f.vc[2][1];
          pixelB = w0 * f.vc[0][2] + w1 * f.vc[1][2] + w2 * f.vc[2][2];
        }
        if (tex && f.hasUV) {
          const double u = w0 * f.uv[0][0] + w1 * f.uv[1][0] + w2 * f.uv[2][0];
          const double v = w0 * f.uv[0][1] + w1 * f.uv[1][1] + w2 * f.uv[2][1];
          const int tx =
              std::min(std::max(static_cast<int>(u * (tex->width - 1)), 0),
                       tex->width - 1);
          const int ty =
              std::min(std::max(static_cast<int>(v * (tex->height - 1)), 0),
                       tex->height - 1);
          const size_t toff =
              (static_cast<size_t>(ty) * tex->width + tx) * 4;
          const double tr = tex->pixels[toff] / 255.0;
          const double tg = tex->pixels[toff + 1] / 255.0;
          const double tb = tex->pixels[toff + 2] / 255.0;
          if (hasBaseColor) {
            pixelR = tr * r;
            pixelG = tg * g;
            pixelB = tb * b;
          } else {
            pixelR = tr;
            pixelG = tg;
            pixelB = tb;
          }
        }
        buffer[offset] = buffer[offset] * (1 - alpha) + pixelR * 255.0 * alpha;
        buffer[offset + 1] =
            buffer[offset + 1] * (1 - alpha) + pixelG * 255.0 * alpha;
        buffer[offset + 2] =
            buffer[offset + 2] * (1 - alpha) + pixelB * 255.0 * alpha;
        buffer[offset + 3] = buffer[offset + 3] * (1 - alpha) + 255.0 * alpha;
      }
    }
  }

  pixels.assign(static_cast<size_t>(size) * size * 4, 0);
  for (int y = 0; y < size; ++y) {
    for (int x = 0; x < size; ++x) {
      const size_t src = (static_cast<size_t>(y) * size + x) * 4;
      const size_t dst = static_cast<size_t>(y) * stride + static_cast<size_t>(x) * 4;
      const double coverage = buffer[src + 3];
      if (!colors.background) {
        if (coverage <= 0)
          continue;
        // Undo the coverage premultiplication so edge pixels keep their
        // colour.
        const double scale = 255.0 / coverage;
        pixels[dst] = static_cast<uint8_t>(
            std::min(255.0, std::max(0.0, buffer[src] * scale)));
        pixels[dst + 1] = static_cast<uint8_t>(
            std::min(255.0, std::max(0.0, buffer[src + 1] * scale)));
        pixels[dst + 2] = static_cast<uint8_t>(
            std::min(255.0, std::max(0.0, buffer[src + 2] * scale)));
        pixels[dst + 3] = static_cast<uint8_t>(
            std::min(255.0, std::max(0.0, coverage)));
        continue;
      }
      // Composite the transparent render onto an opaque background.
      const double alpha = coverage / 255.0;
      pixels[dst] = static_cast<uint8_t>(
          std::min(255.0, buffer[src] + colors.background[0] * (1 - alpha)));
      pixels[dst + 1] = static_cast<uint8_t>(
          std::min(255.0, buffer[src + 1] + colors.background[1] * (1 - alpha)));
      pixels[dst + 2] = static_cast<uint8_t>(
          std::min(255.0, buffer[src + 2] + colors.background[2] * (1 - alpha)));
      pixels[dst + 3] = 255;
    }
  }
  return true;
}

/// Renders an STL file into an RGBA pixel buffer the same way renderToRGBA
/// draws a 3MF model.
inline bool renderSTLToRGBA(const std::string &filename, int size,
                            std::vector<uint8_t> &pixels,
                            const RenderColors &colors = RenderColors(),
                            const ViewRotation &rotation = ViewRotation()) {
  std::vector<Face> faces;
  if (!readSTL(filename, faces))
    return false;
  return renderFacesToRGBA(faces, size, pixels, colors, rotation);
}

struct ViewBounds {
  double minRight, minUp, minBack;
  double maxRight, maxUp, maxBack;
};

struct SilhouetteMask {
  int width, height;
  double originRight, originUp;
  size_t occupiedCount = 0;
  int minX, minY, maxX, maxY;
  std::vector<std::vector<int>> occupiedRows;
};

inline ViewBounds boundsInView(const std::vector<Face> &faces,
                               const double right[3], const double up[3],
                               const double back[3]) {
  ViewBounds bounds{std::numeric_limits<double>::max(),
                    std::numeric_limits<double>::max(),
                    std::numeric_limits<double>::max(),
                    -std::numeric_limits<double>::max(),
                    -std::numeric_limits<double>::max(),
                    -std::numeric_limits<double>::max()};
  for (const auto &face : faces)
    for (const auto &vertex : face.v) {
      const double point[3] = {vertex.x, vertex.y, vertex.z};
      double projected[3] = {};
      const double *axes[3] = {right, up, back};
      for (int axis = 0; axis < 3; ++axis)
        for (int coordinate = 0; coordinate < 3; ++coordinate)
          projected[axis] += point[coordinate] * axes[axis][coordinate];
      bounds.minRight = std::min(bounds.minRight, projected[0]);
      bounds.minUp = std::min(bounds.minUp, projected[1]);
      bounds.minBack = std::min(bounds.minBack, projected[2]);
      bounds.maxRight = std::max(bounds.maxRight, projected[0]);
      bounds.maxUp = std::max(bounds.maxUp, projected[1]);
      bounds.maxBack = std::max(bounds.maxBack, projected[2]);
    }
  return bounds;
}

inline bool insideProjectedTriangle(double x, double y, const double p[3][2]) {
  const auto cross = [](double ax, double ay, double bx, double by) {
    return ax * by - ay * bx;
  };
  const double a = cross(p[1][0] - p[0][0], p[1][1] - p[0][1],
                         x - p[0][0], y - p[0][1]);
  const double b = cross(p[2][0] - p[1][0], p[2][1] - p[1][1],
                         x - p[1][0], y - p[1][1]);
  const double c = cross(p[0][0] - p[2][0], p[0][1] - p[2][1],
                         x - p[2][0], y - p[2][1]);
  return (a >= -1e-9 && b >= -1e-9 && c >= -1e-9) ||
         (a <= 1e-9 && b <= 1e-9 && c <= 1e-9);
}

/// Rasterize the triangles' camera-facing silhouettes into a coarse mask.
/// The one-cell dilation keeps independently packed meshes from touching at
/// the mask resolution while allowing other parts to occupy empty regions
/// inside this object's bounding rectangle.
inline SilhouetteMask makeSilhouetteMask(const std::vector<Face> &faces,
                                         const ViewBounds &bounds,
                                         const double right[3],
                                         const double up[3],
                                         double cellSize) {
  const int innerWidth = std::max(
      1, static_cast<int>(std::ceil((bounds.maxRight - bounds.minRight) /
                                    cellSize)));
  const int innerHeight = std::max(
      1, static_cast<int>(std::ceil((bounds.maxUp - bounds.minUp) /
                                    cellSize)));
  SilhouetteMask mask{innerWidth + 3, innerHeight + 3,
                      bounds.minRight - cellSize, bounds.minUp - cellSize};
  mask.minX = mask.width;
  mask.minY = mask.height;
  mask.maxX = mask.maxY = -1;
  std::vector<uint8_t> raw(static_cast<size_t>(mask.width) * mask.height, 0);
  const auto mark = [&](double x, double y) {
    const int ix = std::max(0, std::min(mask.width - 1,
                                      static_cast<int>(std::floor(x))));
    const int iy = std::max(0, std::min(mask.height - 1,
                                      static_cast<int>(std::floor(y))));
    raw[static_cast<size_t>(iy) * mask.width + ix] = 1;
  };
  for (const auto &face : faces) {
    double p[3][2];
    for (int i = 0; i < 3; ++i) {
      const Vertex &v = face.v[i];
      p[i][0] = (v.x * right[0] + v.y * right[1] + v.z * right[2] -
                 bounds.minRight) /
                    cellSize +
                1;
      p[i][1] = (v.x * up[0] + v.y * up[1] + v.z * up[2] - bounds.minUp) /
                    cellSize +
                1;
      mark(p[i][0], p[i][1]);
    }
    const double area = (p[1][0] - p[0][0]) * (p[2][1] - p[0][1]) -
                        (p[2][0] - p[0][0]) * (p[1][1] - p[0][1]);
    if (std::fabs(area) < 1e-10) {
      for (int edge = 0; edge < 3; ++edge) {
        const double dx = p[(edge + 1) % 3][0] - p[edge][0];
        const double dy = p[(edge + 1) % 3][1] - p[edge][1];
        const int steps = std::max(1, static_cast<int>(
                                          std::ceil(std::max(std::fabs(dx),
                                                             std::fabs(dy)) *
                                                             2)));
        for (int step = 0; step <= steps; ++step) {
          const double t = static_cast<double>(step) / steps;
          mark(p[edge][0] + dx * t, p[edge][1] + dy * t);
        }
      }
      continue;
    }
    const int x0 = std::max(0, static_cast<int>(std::floor(
                                   std::min({p[0][0], p[1][0], p[2][0]}))));
    const int x1 = std::min(mask.width - 1,
                            static_cast<int>(std::ceil(std::max(
                                {p[0][0], p[1][0], p[2][0]}))));
    const int y0 = std::max(0, static_cast<int>(std::floor(
                                   std::min({p[0][1], p[1][1], p[2][1]}))));
    const int y1 = std::min(mask.height - 1,
                            static_cast<int>(std::ceil(std::max(
                                {p[0][1], p[1][1], p[2][1]}))));
    for (int y = y0; y <= y1; ++y)
      for (int x = x0; x <= x1; ++x)
        if (insideProjectedTriangle(x + 0.5, y + 0.5, p) ||
            insideProjectedTriangle(x + 0.25, y + 0.25, p) ||
            insideProjectedTriangle(x + 0.75, y + 0.25, p) ||
            insideProjectedTriangle(x + 0.25, y + 0.75, p) ||
            insideProjectedTriangle(x + 0.75, y + 0.75, p))
          raw[static_cast<size_t>(y) * mask.width + x] = 1;
  }

  std::vector<uint8_t> dilated(raw.size(), 0);
  for (int y = 0; y < mask.height; ++y)
    for (int x = 0; x < mask.width; ++x) {
      if (!raw[static_cast<size_t>(y) * mask.width + x])
        continue;
      for (int dy = -1; dy <= 1; ++dy)
        for (int dx = -1; dx <= 1; ++dx) {
          const int nx = x + dx, ny = y + dy;
          if (nx >= 0 && nx < mask.width && ny >= 0 && ny < mask.height)
            dilated[static_cast<size_t>(ny) * mask.width + nx] = 1;
        }
    }
  mask.occupiedRows.resize(mask.height);
  for (int y = 0; y < mask.height; ++y)
    for (int x = 0; x < mask.width; ++x)
      if (dilated[static_cast<size_t>(y) * mask.width + x]) {
        mask.occupiedRows[y].push_back(x);
        ++mask.occupiedCount;
        mask.minX = std::min(mask.minX, x);
        mask.minY = std::min(mask.minY, y);
        mask.maxX = std::max(mask.maxX, x);
        mask.maxY = std::max(mask.maxY, y);
      }
  if (mask.occupiedCount &&
      (mask.minX != 0 || mask.minY != 0 || mask.maxX != mask.width - 1 ||
       mask.maxY != mask.height - 1)) {
    const int croppedWidth = mask.maxX - mask.minX + 1;
    const int croppedHeight = mask.maxY - mask.minY + 1;
    std::vector<std::vector<int>> croppedRows(croppedHeight);
    for (int y = mask.minY; y <= mask.maxY; ++y)
      for (int x : mask.occupiedRows[y])
        if (x >= mask.minX && x <= mask.maxX)
          croppedRows[y - mask.minY].push_back(x - mask.minX);
    mask.originRight += mask.minX * cellSize;
    mask.originUp += mask.minY * cellSize;
    mask.width = croppedWidth;
    mask.height = croppedHeight;
    mask.minX = mask.minY = 0;
    mask.maxX = mask.width - 1;
    mask.maxY = mask.height - 1;
    mask.occupiedRows = std::move(croppedRows);
  }
  return mask;
}

/// Translate an instance along the camera's screen axes without changing its
/// orientation or scale.
inline void translateFacesInView(std::vector<Face> &faces,
                                 const double right[3], const double up[3],
                                 const double back[3], double dx, double dy,
                                 double dback) {
  for (auto &face : faces)
    for (auto &vertex : face.v) {
      vertex.x += right[0] * dx + up[0] * dy + back[0] * dback;
      vertex.y += right[1] * dx + up[1] * dy + back[1] * dback;
      vertex.z += right[2] * dx + up[2] * dy + back[2] * dback;
    }
}

/// Flattens each build-item instance separately. When requested, pack its
/// projected camera-space bounds into a tight grid, retaining the build-item
/// rotation/scale and discarding its saved position.
inline void readModel(Lib3MF::PModel model, std::vector<Face> &faces,
                      bool arrange = false,
                      const ViewRotation &rotation = ViewRotation(),
                      double *fitBounds = nullptr) {
  auto buildItems = model->GetBuildItems();
  std::vector<std::vector<Face>> instances;
  while (buildItems->MoveNext()) {
    auto item = buildItems->GetCurrent();
    if (!item)
      continue;
    std::vector<Face> instance;
    const Affine xform = arrange ? toAffine(item->GetObjectTransform())
                                 : Affine{};
    collectObject(model, item->GetObjectResourceID(), xform, instance);
    if (!instance.empty())
      instances.push_back(std::move(instance));
  }

  if (!arrange) {
    for (const auto &instance : instances)
      faces.insert(faces.end(), instance.begin(), instance.end());
    return;
  }

  if (instances.empty())
    return;

  const double pi = 3.14159265358979323846;
  const double pi180 = pi / 180.0;
  const double yaw = rotation.z * pi180;
  const double elevation = rotation.y * pi180;
  const double cy = std::cos(yaw), sy = std::sin(yaw);
  const double cp = std::cos(elevation), sp = std::sin(elevation);
  const double baseRight[3] = {-sy, cy, 0};
  const double baseUp[3] = {-cy * sp, -sy * sp, cp};
  const double back[3] = {cy * cp, sy * cp, sp};
  const double roll = rotation.x * pi180;
  const double cr = std::cos(roll), sr = std::sin(roll);
  const double right[3] = {baseRight[0] * cr + baseUp[0] * sr,
                           baseRight[1] * cr + baseUp[1] * sr,
                           baseRight[2] * cr + baseUp[2] * sr};
  const double up[3] = {baseUp[0] * cr - baseRight[0] * sr,
                        baseUp[1] * cr - baseRight[1] * sr,
                        baseUp[2] * cr - baseRight[2] * sr};

  std::vector<ViewBounds> bounds;
  bounds.reserve(instances.size());
  double maxDimension = 0;
  for (const auto &instance : instances) {
    bounds.push_back(boundsInView(instance, right, up, back));
    const ViewBounds &box = bounds.back();
    const double width = box.maxRight - box.minRight;
    const double height = box.maxUp - box.minUp;
    maxDimension = std::max({maxDimension, width, height});
  }
  if (maxDimension <= 0)
    maxDimension = 1;
  const double cellSize = maxDimension / 256.0;
  std::vector<SilhouetteMask> masks;
  masks.reserve(instances.size());
  size_t totalOccupied = 0;
  int maxMaskWidth = 0;
  for (size_t i = 0; i < instances.size(); ++i) {
    masks.push_back(
        makeSilhouetteMask(instances[i], bounds[i], right, up, cellSize));
    totalOccupied += masks.back().occupiedCount;
    maxMaskWidth = std::max(maxMaskWidth, masks.back().width);
  }
  // Pack actual projected triangle coverage, not whole bounding rectangles.
  // This lets small parts use empty regions inside larger, complex parts.
  const int targetWidth = std::max(
      maxMaskWidth, static_cast<int>(std::ceil(std::sqrt(totalOccupied) * 1.5)));
  std::vector<size_t> order(instances.size());
  for (size_t i = 0; i < order.size(); ++i)
    order[i] = i;
  std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
    const size_t areaA =
        static_cast<size_t>(masks[a].width) * masks[a].height;
    const size_t areaB =
        static_cast<size_t>(masks[b].width) * masks[b].height;
    return areaA > areaB;
  });
  std::vector<std::vector<uint8_t>> occupied;
  bool hasLayoutBounds = false;
  int layoutMinX = 0, layoutMinY = 0, layoutMaxX = -1, layoutMaxY = -1;
  bool hasAllBounds = false;
  double allBounds[6] = {};
  for (size_t packedIndex = 0; packedIndex < instances.size(); ++packedIndex) {
    const size_t i = order[packedIndex];
    const SilhouetteMask &mask = masks[i];
    const ViewBounds &box = bounds[i];
    bool found = false;
    int placeX = 0, placeY = 0;
    double bestScore = std::numeric_limits<double>::max();
    double bestCenterDistance = std::numeric_limits<double>::max();
    for (int y = 0; y <= static_cast<int>(occupied.size()); ++y) {
      for (int x = 0; x + mask.width <= targetWidth; ++x) {
        bool overlaps = false;
        for (int row = 0; row < mask.height && !overlaps; ++row) {
          const int targetY = y + row;
          if (targetY >= static_cast<int>(occupied.size()))
            continue;
          for (int column : mask.occupiedRows[row])
            if (occupied[targetY][x + column]) {
              overlaps = true;
              break;
            }
        }
        if (overlaps)
          continue;
        const int minX = hasLayoutBounds
                             ? std::min(layoutMinX, x + mask.minX)
                             : x + mask.minX;
        const int minY = hasLayoutBounds
                             ? std::min(layoutMinY, y + mask.minY)
                             : y + mask.minY;
        const int maxX = hasLayoutBounds
                             ? std::max(layoutMaxX, x + mask.maxX)
                             : x + mask.maxX;
        const int maxY = hasLayoutBounds
                             ? std::max(layoutMaxY, y + mask.maxY)
                             : y + mask.maxY;
        const double newWidth = maxX - minX + 1;
        const double newHeight = maxY - minY + 1;
        const double aspectPenalty = 0.15 * (newWidth - newHeight) *
                                     (newWidth - newHeight);
        const double score = newWidth * newHeight + aspectPenalty;
        const double centerX = (x + mask.minX + x + mask.maxX) / 2.0;
        const double centerY = (y + mask.minY + y + mask.maxY) / 2.0;
        const double oldCenterX =
            hasLayoutBounds ? (layoutMinX + layoutMaxX) / 2.0 : centerX;
        const double oldCenterY =
            hasLayoutBounds ? (layoutMinY + layoutMaxY) / 2.0 : centerY;
        const double centerDistance =
            std::fabs(centerX - oldCenterX) + std::fabs(centerY - oldCenterY);
        if (!found || score < bestScore ||
            (score == bestScore && centerDistance < bestCenterDistance)) {
          found = true;
          bestScore = score;
          bestCenterDistance = centerDistance;
          placeX = x;
          placeY = y;
        }
      }
    }
    if (!found)
      placeY = static_cast<int>(occupied.size());
    if (placeY + mask.height > static_cast<int>(occupied.size()))
      occupied.resize(placeY + mask.height,
                      std::vector<uint8_t>(targetWidth, 0));
    for (int row = 0; row < mask.height; ++row)
      for (int column : mask.occupiedRows[row])
        occupied[placeY + row][placeX + column] = 1;
    if (!hasLayoutBounds) {
      layoutMinX = placeX + mask.minX;
      layoutMinY = placeY + mask.minY;
      layoutMaxX = placeX + mask.maxX;
      layoutMaxY = placeY + mask.maxY;
      hasLayoutBounds = true;
    } else {
      layoutMinX = std::min(layoutMinX, placeX + mask.minX);
      layoutMinY = std::min(layoutMinY, placeY + mask.minY);
      layoutMaxX = std::max(layoutMaxX, placeX + mask.maxX);
      layoutMaxY = std::max(layoutMaxY, placeY + mask.maxY);
    }

    const double centerBack = (box.minBack + box.maxBack) / 2;
    const double dx = placeX * cellSize - mask.originRight;
    const double dy = placeY * cellSize - mask.originUp;
    const double dback = -centerBack;
    translateFacesInView(instances[i], right, up, back,
                         dx, dy, dback);
    const double itemBounds[6] = {
        box.minRight + dx, box.minUp + dy, box.minBack + dback,
        box.maxRight + dx, box.maxUp + dy, box.maxBack + dback};
    if (!hasAllBounds) {
      std::copy(itemBounds, itemBounds + 6, allBounds);
      hasAllBounds = true;
    } else {
      allBounds[0] = std::min(allBounds[0], itemBounds[0]);
      allBounds[1] = std::min(allBounds[1], itemBounds[1]);
      allBounds[2] = std::min(allBounds[2], itemBounds[2]);
      allBounds[3] = std::max(allBounds[3], itemBounds[3]);
      allBounds[4] = std::max(allBounds[4], itemBounds[4]);
      allBounds[5] = std::max(allBounds[5], itemBounds[5]);
    }
  }
  if (fitBounds && hasAllBounds) {
    std::vector<size_t> columnCoverage(targetWidth, 0);
    std::vector<size_t> rowCoverage(occupied.size(), 0);
    size_t coverage = 0;
    for (size_t y = 0; y < occupied.size(); ++y)
      for (int x = 0; x < targetWidth; ++x)
        if (occupied[y][x]) {
          ++columnCoverage[x];
          ++rowCoverage[y];
          ++coverage;
        }
    // Ignore the outermost 1% of sparse mask coverage when framing, so a few
    // isolated pixels do not shrink or offset the main arranged group.
    const size_t trim = coverage / 100;
    auto innerRange = [trim](const std::vector<size_t> &counts) {
      size_t low = 0, high = counts.size() - 1;
      size_t discarded = 0;
      while (low < high && discarded + counts[low] <= trim)
        discarded += counts[low++];
      discarded = 0;
      while (high > low && discarded + counts[high] <= trim)
        discarded += counts[high--];
      return std::pair<size_t, size_t>(low, high);
    };
    const auto xRange = innerRange(columnCoverage);
    const auto yRange = innerRange(rowCoverage);
    fitBounds[0] = xRange.first * cellSize;
    fitBounds[1] = yRange.first * cellSize;
    fitBounds[2] = allBounds[2];
    fitBounds[3] = (xRange.second + 1) * cellSize;
    fitBounds[4] = (yRange.second + 1) * cellSize;
    fitBounds[5] = allBounds[5];
  }
  for (const auto &instance : instances)
    faces.insert(faces.end(), instance.begin(), instance.end());
}

/// Renders the model's build items. Returns false when there is nothing to
/// draw.
inline bool renderToRGBA(Lib3MF::PModel model, int size,
                         std::vector<uint8_t> &pixels,
                         const RenderColors &colors = RenderColors(),
                         const ViewRotation &rotation = ViewRotation(),
                         bool arrange = false) {
  if (size <= 0)
    return false;
  std::vector<Face> faces;
  double fitBounds[6] = {};
  readModel(model, faces, arrange, rotation, arrange ? fitBounds : nullptr);
  return renderFacesToRGBA(faces, size, pixels, colors, rotation, arrange,
                           arrange ? fitBounds : nullptr);
}

/// Encodes an RGBA buffer made by renderToRGBA as a PNG file. Kept here so
/// the Windows shell extension can save rendered previews without pulling
/// in a separate image library.
inline bool writePNG(const char *filename, int size,
                     const std::vector<uint8_t> &rgba) {
  static const uint32_t crcTable[256] = {
      0x00000000, 0x77073096, 0xee0e612c, 0x990951ba, 0x076dc419, 0x706af48f,
      0xe963a535, 0x9e6495a3, 0x0edb8832, 0x79dcb8a4, 0xe0d5e91e, 0x97d2d988,
      0x09b64c2b, 0x7eb17cbd, 0xe7b82d07, 0x90bf1d91, 0x1db71064, 0x6ab020f2,
      0xf3b97148, 0x84be41de, 0x1adad47d, 0x6ddde4eb, 0xf4d4b551, 0x83d385c7,
      0x136c9856, 0x646ba8c0, 0xfd62f97a, 0x8a65c9ec, 0x14015c4f, 0x63066cd9,
      0xfa0f3d63, 0x8d080df5, 0x3b6e20c8, 0x4c69105e, 0xd56041e4, 0xa2677172,
      0x3c03e4d1, 0x4b04d447, 0xd20d85fd, 0xa50ab56b, 0x35b5a8fa, 0x42b2986c,
      0xdbbbc9d6, 0xacbcf940, 0x32d86ce3, 0x45df5c75, 0xdcd60dcf, 0xabd13d59,
      0x26d930ac, 0x51de003a, 0xc8d75180, 0xbfd06116, 0x21b4f4b5, 0x56b3c423,
      0xcfba9599, 0xb8bda50f, 0x2802b89e, 0x5f058808, 0xc60cd9b2, 0xb10be924,
      0x2f6f7c87, 0x58684c11, 0xc1611dab, 0xb6662d3d, 0x76dc4190, 0x01db7106,
      0x98d220bc, 0xefd5102a, 0x71b18589, 0x06b6b51f, 0x9fbfe4a5, 0xe8b8d433,
      0x7807c9a2, 0x0f00f934, 0x9609a88e, 0xe10e9818, 0x7f6a0dbb, 0x086d3d2d,
      0x91646c97, 0xe6635c01, 0x6b6b51f4, 0x1c6c6162, 0x856530d8, 0xf262004e,
      0x6c0695ed, 0x1b01a57b, 0x8208f4c1, 0xf50fc457, 0x65b0d9c6, 0x12b7e950,
      0x8bbeb8ea, 0xfcb9887c, 0x62dd1ddf, 0x15da2d49, 0x8cd37cf3, 0xfbd44c65,
      0x4db26158, 0x3ab551ce, 0xa3bc0074, 0xd4bb30e2, 0x4adfa541, 0x3dd895d7,
      0xa4d1c46d, 0xd3d6f4fb, 0x4369e96a, 0x346ed9fc, 0xad678846, 0xda60b8d0,
      0x44042d73, 0x33031de5, 0xaa0a4c5f, 0xdd0d7cc9, 0x5005713c, 0x270241aa,
      0xbe0b1010, 0xc90c2086, 0x5768b525, 0x206f85b3, 0xb966d409, 0xce61e49f,
      0x5edef90e, 0x29d9c998, 0xb0d09822, 0xc7d7a8b4, 0x59b33d17, 0x2eb40d81,
      0xb7bd5c3b, 0xc0ba6cad, 0xedb88320, 0x9abfb3b6, 0x03b6e20c, 0x74b1d29a,
      0xead54739, 0x9dd277af, 0x04db2615, 0x73dc1683, 0xe3630b12, 0x94643b84,
      0x0d6d6a3e, 0x7a6a5aa8, 0xe40ecf0b, 0x9309ff9d, 0x0a00ae27, 0x7d079eb1,
      0xf00f9344, 0x8708a3d2, 0x1e01f268, 0x6906c2fe, 0xf762575d, 0x806567cb,
      0x196c3671, 0x6e6b06e7, 0xfed41b76, 0x89d32be0, 0x10da7a5a, 0x67dd4acc,
      0xf9b9df6f, 0x8ebeeff9, 0x17b7be43, 0x60b08ed5, 0xd6d6a3e8, 0xa1d1937e,
      0x38d8c2c4, 0x4fdff252, 0xd1bb67f1, 0xa6bc5767, 0x3fb506dd, 0x48b2364b,
      0xd80d2bda, 0xaf0a1b4c, 0x36034af6, 0x41047a60, 0xdf60efc3, 0xa867df55,
      0x316e8eef, 0x4669be79, 0xcb61b38c, 0xbc66831a, 0x256fd2a0, 0x5268e236,
      0xcc0c7795, 0xbb0b4703, 0x220216b9, 0x5505262f, 0xc5ba3bbe, 0xb2bd0b28,
      0x2bb45a92, 0x5cb36a04, 0xc2d7ffa7, 0xb5d0cf31, 0x2cd99e8b, 0x5bdeae1d,
      0x9b64c2b0, 0xec63f226, 0x756aa39c, 0x026d930a, 0x9c0906a9, 0xeb0e363f,
      0x72076785, 0x05005713, 0x95bf4a82, 0xe2b87a14, 0x7bb12bae, 0x0cb61b38,
      0x92d28e9b, 0xe5d5be0d, 0x7cdcefb7, 0x0bdbdf21, 0x86d3d2d4, 0xf1d4e242,
      0x68ddb3f8, 0x1fda836e, 0x81be16cd, 0xf6b9265b, 0x6fb077e1, 0x18b74777,
      0x88085ae6, 0xff0f6a70, 0x66063bca, 0x11010b5c, 0x8f659eff, 0xf862ae69,
      0x616bffd3, 0x166ccf45, 0xa00ae278, 0xd70dd2ee, 0x4e048354, 0x3903b3c2,
      0xa7672661, 0xd06016f7, 0x4969474d, 0x3e6e77db, 0xaed16a4a, 0xd9d65adc,
      0x40df0b66, 0x37d83bf0, 0xa9bcae53, 0xdebb9ec5, 0x47b2cf7f, 0x30b5ffe9,
      0xbdbdf21c, 0xcabac28a, 0x53b39330, 0x24b4a3a6, 0xbad03605, 0xcdd70693,
      0x54de5729, 0x23d967bf, 0xb3667a2e, 0xc4614ab8, 0x5d681b02, 0x2a6f2b94,
      0xb40bbe37, 0xc30c8ea1, 0x5a05df1b, 0x2d02ef8d};
  struct Writer {
    std::vector<uint8_t> out;
    void byte(uint8_t v) { out.push_back(v); }
    void be32(uint32_t v) {
      out.push_back(static_cast<uint8_t>(v >> 24));
      out.push_back(static_cast<uint8_t>(v >> 16));
      out.push_back(static_cast<uint8_t>(v >> 8));
      out.push_back(static_cast<uint8_t>(v));
    }
    void chunk(const char *type, const std::vector<uint8_t> &data) {
      be32(static_cast<uint32_t>(data.size()));
      size_t start = out.size();
      out.insert(out.end(), type, type + 4);
      out.insert(out.end(), data.begin(), data.end());
      uint32_t crc = 0xffffffffu;
      for (size_t i = start; i < out.size(); ++i)
        crc = crcTable[(crc ^ out[i]) & 0xff] ^ (crc >> 8);
      be32(crc ^ 0xffffffffu);
    }
  } w;
  static const uint8_t signature[8] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
  w.out.insert(w.out.end(), signature, signature + 8);
  std::vector<uint8_t> ihdr;
  ihdr.push_back(0);
  ihdr.push_back(0);
  ihdr.push_back(static_cast<uint8_t>(size >> 8));
  ihdr.push_back(static_cast<uint8_t>(size));
  ihdr.push_back(0);
  ihdr.push_back(0);
  ihdr.push_back(static_cast<uint8_t>(size >> 8));
  ihdr.push_back(static_cast<uint8_t>(size));
  ihdr.push_back(8);  // bit depth
  ihdr.push_back(6);  // RGBA
  ihdr.push_back(0);  // deflate
  ihdr.push_back(0);  // adaptive filtering
  ihdr.push_back(0);  // no interlace
  w.chunk("IHDR", ihdr);
  // zlib stream: a stored (uncompressed) deflate block per 65535 bytes.
  std::vector<uint8_t> idat;
  idat.push_back(0x78);
  idat.push_back(0x01);
  std::vector<uint8_t> raw;
  raw.reserve(static_cast<size_t>(size) * (size * 4 + 1));
  for (int y = 0; y < size; ++y) {
    raw.push_back(0); // filter type: none
    const uint8_t *row = &rgba[static_cast<size_t>(y) * size * 4];
    raw.insert(raw.end(), row, row + static_cast<size_t>(size) * 4);
  }
  size_t offset = 0;
  while (offset < raw.size()) {
    size_t block = std::min<size_t>(65535, raw.size() - offset);
    bool last = offset + block == raw.size();
    idat.push_back(last ? 1 : 0);
    idat.push_back(static_cast<uint8_t>(block));
    idat.push_back(static_cast<uint8_t>(block >> 8));
    idat.push_back(static_cast<uint8_t>(~block));
    idat.push_back(static_cast<uint8_t>(~block >> 8));
    idat.insert(idat.end(), raw.begin() + offset, raw.begin() + offset + block);
    offset += block;
  }
  // Adler-32 trailer of the zlib stream.
  uint32_t a = 1, b = 0;
  for (uint8_t v : raw) {
    a = (a + v) % 65521;
    b = (b + a) % 65521;
  }
  const uint32_t adler = (b << 16) | a;
  idat.push_back(static_cast<uint8_t>(adler >> 24));
  idat.push_back(static_cast<uint8_t>(adler >> 16));
  idat.push_back(static_cast<uint8_t>(adler >> 8));
  idat.push_back(static_cast<uint8_t>(adler));
  w.chunk("IDAT", idat);
  std::vector<uint8_t> empty;
  w.chunk("IEND", empty);

  FILE *file = fopen(filename, "wb");
  if (!file)
    return false;
  bool ok = fwrite(w.out.data(), 1, w.out.size(), file) == w.out.size();
  fclose(file);
  return ok;
}

} // namespace render
} // namespace threemf

#endif
