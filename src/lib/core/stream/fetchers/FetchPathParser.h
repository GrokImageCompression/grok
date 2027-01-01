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

#include <string>
#include <stdexcept>

namespace grk
{

class FetchPathParser
{
public:
  static void parseVsiPath(std::string& url, ParsedFetchPath& parsed, const std::string& prefix)
  {
    std::string full_prefix = "/" + prefix + "/";
    grklog.debug("Processing VSI path with prefix '%s': %s", prefix.c_str(),
                 withoutSecrets(url).c_str());
    if(!url.starts_with(full_prefix))
    {
      grklog.error("Invalid VSI path, does not start with %s: %s", full_prefix.c_str(),
                   withoutSecrets(url).c_str());
      throw std::runtime_error("Invalid VSI path: does not start with " + full_prefix);
    }
    url = url.substr(full_prefix.length());
    grklog.debug("Stripped %s prefix, remaining: %s", full_prefix.c_str(),
                 withoutSecrets(url).c_str());

    parseBucketKey(url, parsed, prefix.c_str());
  }

private:
  // Parse bucket and key from path
  static void parseBucketKey(const std::string& path, ParsedFetchPath& parsed,
                             const char* log_context)
  {
    size_t bucket_end = path.find_first_of("/?");
    if(bucket_end == std::string::npos || path[bucket_end] == '?')
    {
      grklog.error("Invalid %s URL: no key after bucket in path: %s", log_context,
                   withoutSecrets(path).c_str());
      throw std::runtime_error(std::string("Invalid ") + log_context + " URL: no key after bucket");
    }
    parsed.bucket = path.substr(0, bucket_end);
    parsed.key = path.substr(bucket_end + 1);
    grklog.debug("%s parsed: bucket=%s, key=%s", log_context, withoutSecrets(parsed.bucket).c_str(),
                 withoutSecrets(parsed.key).c_str());
  }
};

} // namespace grk