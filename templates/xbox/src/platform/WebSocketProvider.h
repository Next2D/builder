// WebSocket の通信側 (Next2DWebSocketProvider) のうち、コアが自分で持っている既定の実装。
#pragma once

#include "core/next2d_host_core.h"

namespace next2d::websocket {

// この環境でコアが用意している通信側を返す。無ければ nullptr
// (その場合、埋め込み側が next2d_host_set_websocket_provider で渡さない限り、接続は失敗として届く)。
const Next2DWebSocketProvider* DefaultProvider();

} // namespace next2d::websocket
