# `hub/` — Unified Control Plane, Pairing & Self-Hosted Signaling

Go control-plane daemon implementing `TileControlBus` ([../docs/CONTRACTS.md](../docs/CONTRACTS.md)):
- Unified 6-digit one-time pairing and long-term public-key trust registry
- Local self-hosted signaling/relay orchestration (wrapping `crossdesk-server`)
- Multi-NIC endpoint discovery and automatic failover
- Spatial focus QoS and off-FOV stream pause/resume orchestration
