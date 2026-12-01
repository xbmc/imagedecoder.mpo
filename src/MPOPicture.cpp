/*
 *  Copyright (C) 2005-2021 Team Kodi
 *  https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSE.md for more information.
 */

#include "MPOPicture.h"

#include "../lib/TinyEXIF/TinyEXIF.h"

#include <algorithm>
#include <cmath>
#include <csetjmp>
#include <cstdlib>
#include <iostream>
#include <kodi/Filesystem.h>

namespace
{

// libjpeg's default error_exit calls exit(), and libmpo installs it via
// jpeg_std_error() without overriding it, so a malformed file terminates Kodi
// rather than failing the decode. mpo_decompress_error_exit() can only replace
// the function pointer, not attach state to it, so the jump target is
// thread-local; each decoder instance is driven from one thread at a time.
thread_local std::jmp_buf s_jpegEscape;

void MpoFatalError(j_common_ptr cinfo)
{
  char message[JMSG_LENGTH_MAX] = {};
  (*cinfo->err->format_message)(cinfo, message);
  kodi::Log(ADDON_LOG_ERROR, "libjpeg: %s", message);
  std::longjmp(s_jpegEscape, 1);
}

} // namespace

MPOPicture::MPOPicture(const kodi::addon::IInstanceInfo& instance)
  : CInstanceImageDecoder(instance)
{
}

MPOPicture::~MPOPicture()
{
  if (m_allocated)
    mpo_destroy_decompress(&m_mpoinfo);
  m_allocated = false;
}

bool MPOPicture::SupportsFile(const std::string& file)
{
  kodi::vfs::CFile fileData;
  if (!fileData.OpenFile(file))
    return false;

  std::vector<uint8_t> buffer(fileData.GetLength());
  fileData.Read(buffer.data(), buffer.size());

  mpo_decompress_struct mpoinfo;
  mpo_create_decompress(&mpoinfo);
  mpo_decompress_error_exit(&mpoinfo, MpoFatalError);
  if (setjmp(s_jpegEscape))
  {
    mpo_destroy_decompress(&mpoinfo);
    return false;
  }

  mpo_mem_src(&mpoinfo, buffer.data(), buffer.size());
  const bool ret = mpo_read_header(&mpoinfo);
  mpo_destroy_decompress(&mpoinfo);
  return ret;
}

bool MPOPicture::ReadTag(const std::string& file, kodi::addon::ImageDecoderInfoTag& tag)
{
  kodi::vfs::CFile fileData;
  if (!fileData.OpenFile(file))
    return false;

  const size_t length = fileData.GetLength();

  std::vector<uint8_t> buffer(length);
  fileData.Read(buffer.data(), buffer.size());

  TinyEXIF::EXIFInfo imageEXIF;
  if (imageEXIF.parseFrom(buffer.data(), buffer.size()) != 0)
    return false;

  tag.SetWidth(imageEXIF.ImageWidth);
  tag.SetHeight(imageEXIF.ImageHeight);

  switch (imageEXIF.Orientation)
  {
    case 3:
      tag.SetOrientation(ADDON_IMG_ORIENTATION_ROTATE_180_CCW);
      break;
    case 5:
      tag.SetOrientation(ADDON_IMG_ORIENTATION_ROTATE_90_CCW);
      break;
    case 6:
      tag.SetOrientation(ADDON_IMG_ORIENTATION_ROTATE_270_CCW);
      break;
    default:
      tag.SetOrientation(ADDON_IMG_ORIENTATION_NONE);
      break;
  }

  std::string dateTime;
  if (!imageEXIF.DateTimeOriginal.empty())
    dateTime = imageEXIF.DateTimeOriginal;
  else if (!imageEXIF.DateTime.empty())
    dateTime = imageEXIF.DateTime;
  else if (!imageEXIF.DateTimeDigitized.empty())
    dateTime = imageEXIF.DateTimeDigitized;
  if (dateTime.size() == 19)
  {
    struct tm tm = {0};
    tm.tm_year = atoi(dateTime.substr(0, 4).c_str()) - 1900;
    tm.tm_mon = atoi(dateTime.substr(5, 2).c_str()) - 1;
    tm.tm_mday = atoi(dateTime.substr(8, 2).c_str());
    tm.tm_hour = atoi(dateTime.substr(11, 2).c_str());
    tm.tm_min = atoi(dateTime.substr(14, 2).c_str());
    tm.tm_sec = atoi(dateTime.substr(17, 2).c_str());
    tm.tm_isdst = -1; // Assume local daylight setting per date/time
    tag.SetTimeCreated(mktime(&tm));
  }
  tag.SetDistance(imageEXIF.SubjectDistance);
  tag.SetISOSpeed(imageEXIF.ISOSpeedRatings);
  tag.SetFocalLength(imageEXIF.FocalLength);
  tag.SetFocalLengthIn35mmFormat(imageEXIF.LensInfo.FocalLengthIn35mm);
  tag.SetCameraManufacturer(imageEXIF.Make);
  tag.SetCameraModel(imageEXIF.Model);
  tag.SetExposureBias(imageEXIF.ExposureBiasValue);
  tag.SetExposureTime(imageEXIF.ExposureTime);
  tag.SetExposureProgram(static_cast<ADDON_IMG_EXPOSURE_PROGRAM>(imageEXIF.ExposureProgram));
  tag.SetMeteringMode(static_cast<ADDON_IMG_METERING_MODE>(imageEXIF.MeteringMode));
  tag.SetApertureFNumber(imageEXIF.FNumber);
  tag.SetFlashUsed(static_cast<ADDON_IMG_FLASH_TYPE>(imageEXIF.Flash));
  tag.SetLightSource(static_cast<ADDON_IMG_LIGHT_SOURCE>(imageEXIF.LightSource));
  tag.SetDescription(imageEXIF.ImageDescription);
  tag.SetDigitalZoomRatio(imageEXIF.LensInfo.DigitalZoomRatio);

  if (imageEXIF.GeoLocation.hasLatLon() && imageEXIF.GeoLocation.hasAltitude() &&
      isalpha(imageEXIF.GeoLocation.LatComponents.direction))
  {
    float lat[] = {static_cast<float>(imageEXIF.GeoLocation.LatComponents.degrees),
                   static_cast<float>(imageEXIF.GeoLocation.LatComponents.minutes),
                   static_cast<float>(imageEXIF.GeoLocation.LatComponents.seconds)};

    float lon[] = {static_cast<float>(imageEXIF.GeoLocation.LonComponents.degrees),
                   static_cast<float>(imageEXIF.GeoLocation.LonComponents.minutes),
                   static_cast<float>(imageEXIF.GeoLocation.LonComponents.seconds)};
    tag.SetGPSInfo(true, imageEXIF.GeoLocation.LatComponents.direction, lat,
                   imageEXIF.GeoLocation.LonComponents.direction, lon,
                   imageEXIF.GeoLocation.AltitudeRef, imageEXIF.GeoLocation.Altitude);
  }

  return true;
}

bool MPOPicture::LoadImageFromMemory(const std::string& mimetype,
                                     const uint8_t* buffer,
                                     size_t bufSize,
                                     unsigned int& width,
                                     unsigned int& height)
{
  // make a copy of data as we need it at decode time.
  m_data.resize(bufSize);
  std::copy(buffer, buffer + bufSize, m_data.begin());
  mpo_create_decompress(&m_mpoinfo);
  mpo_decompress_error_exit(&m_mpoinfo, MpoFatalError);
  if (setjmp(s_jpegEscape))
  {
    mpo_destroy_decompress(&m_mpoinfo);
    return false;
  }

  mpo_mem_src(&m_mpoinfo, m_data.data(), m_data.size());
  if (!mpo_read_header(&m_mpoinfo))
  {
    mpo_destroy_decompress(&m_mpoinfo);
    return false;
  }
  m_allocated = true;
  m_images = mpo_get_number_images(&m_mpoinfo);

  m_width = width = 1920;
  m_height = height = 1080;

  return true;
}

bool MPOPicture::Decode(uint8_t* pixels,
                        size_t pixelBufferSize,
                        unsigned int width,
                        unsigned int height,
                        unsigned int pitch,
                        ADDON_IMG_FMT format)
{
  if (format != ADDON_IMG_FMT_A8R8G8B8)
  {
    kodi::Log(ADDON_LOG_ERROR, "%s: Unsupported target format (%d)", __func__,
              static_cast<int>(format));
    return false;
  }

  // Render full-resolution requests as 3D Half-SBS, and smaller thumbnail
  // requests as a single 2D image using the primary (left) eye.
  const bool isThumbnail = (width < m_width || height < m_height);
  const unsigned int minWidth = isThumbnail ? 1 : 2;

  if (!pixels || width < minWidth || height < 1 || pitch < width * 4 ||
      pixelBufferSize < static_cast<size_t>(height) * pitch)
  {
    kodi::Log(ADDON_LOG_ERROR,
              "%s: Invalid destination buffer (size=%zu, width=%u, height=%u, pitch=%u)",
              __func__, pixelBufferSize, width, height, pitch);
    return false;
  }

  const size_t maxImages = isThumbnail ? 1 : 2;
  const int targetH = static_cast<int>(height);
  const int quadrantW = isThumbnail ? static_cast<int>(width) : static_cast<int>(width / 2);

  // Fill destination buffer with opaque black (BGRA = 0xFF000000)
  for (unsigned int y = 0; y < height; ++y)
  {
    uint32_t* rowPixels = reinterpret_cast<uint32_t*>(pixels + static_cast<size_t>(y) * pitch);
    for (unsigned int x = 0; x < width; ++x)
    {
      rowPixels[x] = 0xFF000000;
    }
  }

  m_mpoinfo.cinfo.cinfo.out_color_space = JCS_RGB;

  // Volatile ensures pointer state survives setjmp/longjmp across optimization levels
  uint8_t* volatile eyeBuffer = nullptr;

  if (setjmp(s_jpegEscape))
  {
    if (eyeBuffer)
      std::free(eyeBuffer);
    return false;
  }

  size_t image = 0;
  while (image < m_images && image < maxImages)
  {
    mpo_start_decompress(&m_mpoinfo);

    const int srcW = static_cast<int>(m_mpoinfo.cinfo.cinfo.output_width);
    const int srcH = static_cast<int>(m_mpoinfo.cinfo.cinfo.output_height);
    const int components = m_mpoinfo.cinfo.cinfo.output_components;

    // Validate 3-component RGB output for every eye, since mpo_start_decompress()
    // re-reads the JPEG header for subsequent images and may reset out_color_space.
    if (srcW <= 0 || srcH <= 0 || srcW > 16384 || srcH > 16384 || components != 3 ||
        m_mpoinfo.cinfo.cinfo.out_color_space != JCS_RGB)
    {
      kodi::Log(ADDON_LOG_ERROR, "%s: Unsupported eye dimensions or color format (%dx%d, %d)",
                __func__, srcW, srcH, components);
      jpeg_abort_decompress(&m_mpoinfo.cinfo.cinfo);
      return false;
    }

    uint8_t* rawBuffer = static_cast<uint8_t*>(std::malloc(static_cast<size_t>(srcW) * srcH * 3));
    if (!rawBuffer)
    {
      jpeg_abort_decompress(&m_mpoinfo.cinfo.cinfo);
      return false;
    }
    eyeBuffer = rawBuffer;

    int lines = 0;
    while (lines < srcH)
    {
      JSAMPROW row_pointer = rawBuffer + (static_cast<size_t>(lines) * srcW * 3);
      if (mpo_read_scanlines(&m_mpoinfo, &row_pointer, 1) != 1)
      {
        eyeBuffer = nullptr;
        std::free(rawBuffer);
        jpeg_abort_decompress(&m_mpoinfo.cinfo.cinfo);
        return false;
      }
      lines++;
    }

    mpo_finish_decompress(&m_mpoinfo);

    // Preserve original aspect ratio. In Half-SBS mode, the display stretches
    // each quadrant horizontally by 2x, so effective 2D width is quadrantW * 2.
    const float effective2DW = isThumbnail ? static_cast<float>(quadrantW)
                                           : static_cast<float>(quadrantW) * 2.0f;
    const float effective2DH = static_cast<float>(targetH);
    const float scale = std::min(effective2DW / static_cast<float>(srcW),
                                 effective2DH / static_cast<float>(srcH));

    const float halfSbsFactor = isThumbnail ? 1.0f : 0.5f;
    const int scaledW = std::max(1, std::min(quadrantW,
                                 static_cast<int>(std::lround(srcW * scale * halfSbsFactor))));
    const int scaledH = std::max(1, std::min(targetH,
                                 static_cast<int>(std::lround(srcH * scale))));

    const int quadrantX = (image == 0) ? 0 : quadrantW;
    const int offsetX = quadrantX + (quadrantW - scaledW) / 2;
    const int offsetY = (targetH - scaledH) / 2;

    const float xRatio = static_cast<float>(srcW) / static_cast<float>(scaledW);
    const float yRatio = static_cast<float>(srcH) / static_cast<float>(scaledH);

    for (int dy = 0; dy < scaledH; ++dy)
    {
      float srcY = dy * yRatio;
      int y0 = static_cast<int>(srcY);
      int y1 = (y0 + 1 < srcH) ? y0 + 1 : y0;
      float yDiff = srcY - y0;

      uint8_t* dstRow = pixels + static_cast<size_t>(offsetY + dy) * pitch +
                        static_cast<size_t>(offsetX) * 4;

      for (int dx = 0; dx < scaledW; ++dx)
      {
        float srcX = dx * xRatio;
        int x0 = static_cast<int>(srcX);
        int x1 = (x0 + 1 < srcW) ? x0 + 1 : x0;
        float xDiff = srcX - x0;

        const uint8_t* p00 = rawBuffer + (static_cast<size_t>(y0) * srcW + x0) * 3;
        const uint8_t* p10 = rawBuffer + (static_cast<size_t>(y0) * srcW + x1) * 3;
        const uint8_t* p01 = rawBuffer + (static_cast<size_t>(y1) * srcW + x0) * 3;
        const uint8_t* p11 = rawBuffer + (static_cast<size_t>(y1) * srcW + x1) * 3;

        for (int c = 0; c < 3; ++c)
        {
          float top = p00[c] * (1.0f - xDiff) + p10[c] * xDiff;
          float bottom = p01[c] * (1.0f - xDiff) + p11[c] * xDiff;
          float val = top * (1.0f - yDiff) + bottom * yDiff;

          dstRow[dx * 4 + (2 - c)] = static_cast<uint8_t>(val);
        }
        dstRow[dx * 4 + 3] = 0xFF;
      }
    }

    eyeBuffer = nullptr;
    std::free(rawBuffer);
    ++image;
  }

  return true;
}

class ATTR_DLL_LOCAL CMyAddon : public kodi::addon::CAddonBase
{
public:
  CMyAddon() = default;
  ADDON_STATUS CreateInstance(const kodi::addon::IInstanceInfo& instance,
                              KODI_ADDON_INSTANCE_HDL& hdl) override
  {
    hdl = new MPOPicture(instance);
    return ADDON_STATUS_OK;
  }
};

ADDONCREATOR(CMyAddon)
