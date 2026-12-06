#pragma once
#include <memory>
#include <thread>

class UiState;
class DatabaseManager;

namespace Streaming {
    class Service {
      public:
        Service(std::shared_ptr<UiState> state, std::shared_ptr<DatabaseManager> database);
        ~Service();
        Service(const Service&) = delete;
        Service& operator=(const Service&) = delete;
        void Stop();

      private:
        void Run(std::stop_token stop);
        std::shared_ptr<UiState> m_state;
        std::shared_ptr<DatabaseManager> m_database;
        std::jthread m_thread;
    };
}
