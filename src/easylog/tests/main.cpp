/*
 * Copyright (c) 2023, Alibaba Group Holding Limited;
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#define DOCTEST_CONFIG_IMPLEMENT

#include <cstdlib>
#include <string_view>
#include <thread>
#include <ylt/easylog.hpp>

#include "doctest.h"

// doctest comments
// 'function' : must be 'attribute' - see issue #182
DOCTEST_MSVC_SUPPRESS_WARNING_WITH_PUSH(4007)
int main(int argc, char** argv) {
  const std::string_view mode = argc == 2 ? argv[1] : "";
  if (mode == "--critical") {
    ELOG_CRITICAL << "critical exit";
    return EXIT_SUCCESS;
  }
  if (mode == "--appender-exit-during-shutdown") {
    easylog::init_log<17>(easylog::Severity::WARN, "appender_exit.txt", true,
                          false);
    MELOG_WARN(17) << "queued before shutdown";
    easylog::add_appender<17>([](easylog::record_t&) {
      auto& log = easylog::logger<17>::instance();
      std::thread([&log] {
        log.shutdown();
      }).detach();
      // Wait for shutdown to close admission while this callback is active.
      while (log.check_severity(easylog::Severity::WARN)) {
        std::this_thread::yield();
      }
      std::exit(42);
    });
    MELOG_WARN(17) << "outer";
    return EXIT_SUCCESS;
  }
  if (mode == "--appender-exit" || mode == "--appender-exit-deferred" ||
      mode == "--appender-critical") {
    easylog::init_log<17>(easylog::Severity::WARN, "", false, false);
    easylog::add_appender<17>([mode](easylog::record_t&) {
      if (mode == "--appender-exit-deferred") {
        easylog::logger<17>::instance().shutdown();
      }
      if (mode != "--appender-critical") {
        std::exit(42);
      }
      easylog::init_log<18>(easylog::Severity::WARN, "appender_critical.txt",
                            true, false);
      MELOG_CRITICAL(18) << "critical exit from appender";
    });
    MELOG_WARN(17) << "outer";
    return EXIT_SUCCESS;
  }
  return doctest::Context(argc, argv).run();
}
DOCTEST_MSVC_SUPPRESS_WARNING_POP
