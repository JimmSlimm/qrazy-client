#pragma once
// The owner's private dev server (qlrace2 private-server.js): its addresses, once, for both platforms.
namespace nc::privateServer {
inline constexpr char origin[] = "https://qrazy.localhost:5173";
inline constexpr char home[] = "https://qrazy.localhost:5173/";
inline constexpr char hub[] = "wss://qrazy.localhost:5173/mp";
inline constexpr char test[] = "wss://qrazy.localhost:5173/mp/rooms/test";
}  // namespace nc::privateServer
