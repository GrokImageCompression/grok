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

#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>

#include <sys/wait.h>
#include <unistd.h>

#include "grok.h"

namespace
{
const time_t HOUR = 3600;
const uint32_t NUM_OPENS = 2;

struct ExpirationCase
{
  std::string expiration;
  bool isCached;
};

void discardLog(const char*, void*) {}

std::string dateAndTime(time_t time)
{
  char text[32];
  strftime(text, sizeof(text), "%Y-%m-%dT%H:%M:%S", gmtime(&time));
  return text;
}

void openStream(void)
{
  grk_decompress_parameters params = {};
  grk_stream_params streamParams = {};
  streamParams.is_read_stream = true;
  streamParams.s3_use_https = -1;
  snprintf(streamParams.s3_endpoint, sizeof(streamParams.s3_endpoint), "http://127.0.0.1:1");
  snprintf(streamParams.file, sizeof(streamParams.file), "/vsis3/bucket/key.jp2");
  if(grk_object* codec = grk_decompress_init(&streamParams, &params))
    grk_object_unref(codec);
}

void openStreamsInChildProcess(void)
{
  pid_t child = fork();
  if(child == 0)
  {
    grk_msg_handlers handlers = {};
    handlers.info_callback = discardLog;
    handlers.debug_callback = discardLog;
    handlers.trace_callback = discardLog;
    handlers.warn_callback = discardLog;
    handlers.error_callback = discardLog;
    grk_set_msg_handlers(handlers);
    for(uint32_t i = 0; i < NUM_OPENS; ++i)
      openStream();
    _exit(0);
  }
  waitpid(child, nullptr, 0);
}

uintmax_t credentialProcessRuns(const std::filesystem::path& directory,
                                const std::string& expiration)
{
  const auto runs = directory / "runs";
  const auto credentials = directory / "credentials.json";
  const auto config = directory / "config";
  std::ofstream(runs).close();
  std::ofstream(credentials)
      << R"({"Version": 1, "AccessKeyId": "key", "SecretAccessKey": "secret")"
      << (expiration.empty() ? "" : R"(, "Expiration": ")" + expiration + '"') << "}\n";
  std::ofstream(config) << "[default]\ncredential_process = printf x >> " << runs.string()
                        << " && cat " << credentials.string() << "\n";
  setenv("AWS_CONFIG_FILE", config.c_str(), 1);
  openStreamsInChildProcess();
  return std::filesystem::file_size(runs);
}
} // namespace

int main(void)
{
  for(const char* name :
      {"AWS_ACCESS_KEY_ID", "AWS_SECRET_ACCESS_KEY", "AWS_NO_SIGN_REQUEST", "AWS_PROFILE",
       "AWS_DEFAULT_PROFILE", "AWS_ROLE_ARN", "AWS_WEB_IDENTITY_TOKEN_FILE"})
    unsetenv(name);
  setenv("AWS_REGION", "us-east-1", 1);
  setenv("GRK_AWS_AUTODETECT_EC2_DISABLE", "YES", 1);

  std::string directory = (std::filesystem::temp_directory_path() / "grk_s3_XXXXXX").string();
  if(!mkdtemp(directory.data()))
  {
    perror("cannot create a temporary directory");
    return 1;
  }
  setenv("GRK_AWS_CREDENTIALS_FILE", (directory + "/missing").c_str(), 1);

  const time_t now = time(nullptr);
  const std::string inOneHour = dateAndTime(now + HOUR);
  const std::string oneHourAgoInPlusFive = dateAndTime(now + 4 * HOUR);
  const std::string inOneHourInMinusFive = dateAndTime(now - 4 * HOUR);
  const ExpirationCase expirationCases[] = {
      {"", true},
      {inOneHour, true},
      {inOneHour + "Z", true},
      {inOneHour + "UTC", true},
      {inOneHour + ".123Z", true},
      {dateAndTime(now - HOUR) + "Z", false},
      {inOneHourInMinusFive + "-05:00", true},
      {inOneHourInMinusFive + "-0500", true},
      {inOneHourInMinusFive + "-05", true},
      {oneHourAgoInPlusFive + "+05:00", false},
      {oneHourAgoInPlusFive + "+05:30", false},
      {"2999-13-01T00:00:00Z", false},
      {"2999-02-30T00:00:00Z", false},
      {"2999-01-01T24:00:00Z", false},
      {"2999-01-01T00:00:00Zjunk", false},
      {"2999-01-01T00:00:00+99:00", false},
      {"tomorrow", false},
  };

  int status = 0;
  for(const auto& expirationCase : expirationCases)
  {
    const uintmax_t runs = credentialProcessRuns(directory, expirationCase.expiration);
    const uintmax_t expectedRuns = expirationCase.isCached ? 1 : NUM_OPENS;
    if(runs != expectedRuns)
    {
      fprintf(stderr, "expiration '%s': credential_process ran %ju times, expected %ju\n",
              expirationCase.expiration.c_str(), runs, expectedRuns);
      status = 1;
    }
  }
  std::filesystem::remove_all(directory);
  return status;
}
