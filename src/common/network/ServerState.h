#pragma once

enum class ServerState {
    Stopped,
    Starting,
    Listening,
    Stopping,
    Failed,
    Unknown
};
