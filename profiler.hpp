/*
*   BSD 3-Clause License, see file labled 'LICENSE' for the full License.
*   Copyright (c) 2026, Peter Ferranti
*   All rights reserved.
*/

#ifndef PROFILER_HPP_
#define PROFILER_HPP_

#include "vendor/ThreadPool/vendor/ADVClock/advclock.hpp"
#include "vendor/PlatformDetection/PlatformDetection.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <fstream>
#include <iomanip>
#include <locale>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>

#if defined(_BUILD_PLATFORM_WINDOWS)
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <windows.h>
#elif defined(_BUILD_PLATFORM_LINUX)
    #include <sys/syscall.h>
    #include <unistd.h>
#else
    #error Unsupported profiler platform
#endif

namespace Profiler {
    class Session {
        public:
        typedef std::lock_guard<std::mutex> Lock;

        struct Result {
            std::string Name;
            std::uint64_t ID;
            std::chrono::nanoseconds Start;
            std::chrono::nanoseconds Elapsed;
        };

        static bool SessionExists(const std::string& SessionName) {
            Lock lock(_SMTX);
            return _Sessions.contains(SessionName);
        }

        static Session& BeginSession(const std::string& SessionName) {
            return BeginSession(SessionName, SessionName + ".profile");
        }

        static Session& BeginSession(const std::string& SessionName, const std::string& FilePath) {
            Lock lock(_SMTX);
            const auto self{_Sessions.find(SessionName)};
            if(self != _Sessions.end())
                return *self->second;
            return *(_Sessions[SessionName] = std::shared_ptr<Session>(new Session(SessionName, FilePath)));
        }

        static Session& GetSession(const std::string& SessionName) {
            return BeginSession(SessionName);
        }

        static void SaveResult(const std::string& SessionName, Result R) {
            Lock lock(_SMTX);
            const auto self{_Sessions.find(SessionName)};
            if(self == _Sessions.end()) return;

            auto& state{*self->second->m_state};
            Lock stateLock(state.m_mtx);

            if(state.m_isRunning) {
                state.m_pendingResults.emplace_back(std::move(R));
                state.m_cv.notify_one();
            }
        }

        static void EndSession(const std::string& SessionName) {
            Lock lock(_SMTX);
            _Sessions.erase(SessionName);
        }

        static void EndAllSessions() {
            Lock lock(_SMTX);
            _Sessions.clear();
        }

        bool HasFailed() const {
            Lock lock(m_state->m_mtx);
            return m_state->m_hasFailed;
        }

        private:
        struct State {
            const ADVClock::TimePoint m_begin{ADVClock::now()};
            bool m_isRunning{true};
            bool m_isComplete{false};
            bool m_hasFailed{false};
            std::mutex m_mtx{};
            std::condition_variable m_cv{};
            std::deque<Result> m_pendingResults{};
        };

        inline static std::mutex _SMTX{};
        inline static std::unordered_map<std::string, std::shared_ptr<Session>> _Sessions{};

        const std::string m_name;
        const std::string m_filePath;
        std::shared_ptr<State> m_state;

        static void Internal(const std::shared_ptr<State>& state, std::ofstream S) noexcept {
            bool failed{false};

            try {
                S.exceptions(std::ios::badbit | std::ios::failbit);
                S.imbue(std::locale::classic());
                S << std::setprecision(8) << std::fixed
                  << "{\"otherData\":{},\"traceEvents\":[{}";
                S.flush();

                std::deque<Result> results{};

                while(true) {
                    {
                        std::unique_lock lock(state->m_mtx);
                        state->m_cv.wait(lock, [&]() {
                            return !state->m_isRunning || !state->m_pendingResults.empty();
                        });

                        if(!state->m_isRunning && state->m_pendingResults.empty())
                            break;

                        results.swap(state->m_pendingResults);
                    }

                    for(const auto& R : results) {
                        S << ",{"
                          << "\"cat\":\"function\","
                          << "\"dur\":" << ADVClock::elapsedRuntimeCast<double>(R.Elapsed, ADVClock::Precision::MicroS) << ','
                          << "\"name\":\"";

                        for(const unsigned char c : R.Name) {
                            switch(c) {
                                case '"':  S << "\\\""; break;
                                case '\\': S << "\\\\"; break;
                                case '\b': S << "\\b";  break;
                                case '\f': S << "\\f";  break;
                                case '\n': S << "\\n";  break;
                                case '\r': S << "\\r";  break;
                                case '\t': S << "\\t";  break;
                                default:
                                    if(c < 0x20) {
                                        constexpr char hex[]{"0123456789abcdef"};
                                        S << "\\u00" << hex[c >> 4] << hex[c & 0x0F];
                                    }
                                    else {
                                        S << static_cast<char>(c);
                                    }
                                    break;
                            }
                        }

                        S << "\","
                          << "\"ph\":\"X\","
                          << "\"pid\":0,"
                          << "\"tid\":" << R.ID << ','
                          << "\"ts\":" << ADVClock::elapsedRuntimeCast<double>(R.Start, ADVClock::Precision::MicroS)
                          << "}";
                    }

                    results.clear();
                    S.flush();
                }

                S << "]}";
                S.flush();
                S.close();
            }
            catch(...) {
                failed = true;
            }

            {
                Lock lock(state->m_mtx);
                state->m_hasFailed = failed;
                state->m_isRunning = false;
                state->m_isComplete = true;
                state->m_pendingResults.clear();
            }

            state->m_cv.notify_all();
        }

        Session(const std::string& Name, const std::string& FilePath) :
            m_name(Name),
            m_filePath(FilePath),
            m_state(std::make_shared<State>()) {

            std::ofstream S(m_filePath);

            if(!S.is_open())
                throw std::runtime_error("Could not open profiler output: " + m_filePath);

            std::thread([state = m_state, S = std::move(S)]() mutable {
                Internal(state, std::move(S));
            }).detach();
        }

        public:
        Session(const Session&) = delete;
        Session& operator=(const Session&) = delete;
        Session(Session&&) = delete;
        Session& operator=(Session&&) = delete;

        ~Session() {
            std::unique_lock lock(m_state->m_mtx);
            m_state->m_isRunning = false;
            m_state->m_cv.notify_all();

            m_state->m_cv.wait(lock, [&]() {
                return m_state->m_isComplete;
            });
        }

        class ProfileScope {
            private:
            std::shared_ptr<State> m_state;
            Result m_result;

            public:
            ProfileScope(const std::string& SessionName, const std::string& Name) {
                {
                    Lock lock(_SMTX);
                    auto& self{_Sessions[SessionName]};

                    if(!self)
                        self = std::shared_ptr<Session>(new Session(SessionName, SessionName + ".profile"));

                    m_state = self->m_state;
                }

                m_result.Name = Name;

                #if defined(_BUILD_PLATFORM_WINDOWS)
                    m_result.ID = static_cast<std::uint64_t>(GetCurrentThreadId());
                #elif defined(_BUILD_PLATFORM_LINUX)
                    m_result.ID = static_cast<std::uint64_t>(syscall(SYS_gettid));
                #endif

                m_result.Start = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    ADVClock::now() - m_state->m_begin
                );
            }

            ProfileScope(const ProfileScope&) = delete;
            ProfileScope& operator=(const ProfileScope&) = delete;
            ProfileScope(ProfileScope&&) = delete;
            ProfileScope& operator=(ProfileScope&&) = delete;

            ~ProfileScope() noexcept {
                try {
                    m_result.Elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        ADVClock::now() - m_state->m_begin
                    ) - m_result.Start;

                    Lock lock(m_state->m_mtx);

                    if(m_state->m_isRunning) {
                        m_state->m_pendingResults.emplace_back(std::move(m_result));
                        m_state->m_cv.notify_one();
                    }
                }
                catch(...) {}
            }
        };
    };
}

#endif
