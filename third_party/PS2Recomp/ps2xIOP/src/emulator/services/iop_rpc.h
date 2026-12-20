#pragma once

#include "ps2x/iop/iop_types.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <unordered_map>

namespace ps2x::iop
{
    class IopHost;
}

namespace ps2x::iop::detail
{
    struct IopCpuState;
    class IopKernel;
    class IopMemory;

    class IopGuestExecutor
    {
    public:
        virtual ~IopGuestExecutor() = default;

        [[nodiscard]] virtual uint32_t executeGuestFunction(uint32_t address,
                                                            uint32_t a0,
                                                            uint32_t a1,
                                                            uint32_t a2,
                                                            uint32_t a3,
                                                            uint32_t gp) = 0;
        [[nodiscard]] virtual uint32_t executeGuestFunctionWithBudget(uint32_t address,
                                                                      uint32_t a0,
                                                                      uint32_t a1,
                                                                      uint32_t a2,
                                                                      uint32_t a3,
                                                                      uint32_t gp,
                                                                      uint32_t instructionBudget)
        {
            return executeGuestFunction(address, a0, a1, a2, a3, gp);
        }
    };

    class IopRpcBridge
    {
    public:
        IopRpcBridge(IopHost &host, IopMemory &memory, IopKernel &kernel) noexcept;

        void reset();
        [[nodiscard]] bool dispatchSifManImport(uint16_t ordinal, IopCpuState &cpu);
        [[nodiscard]] bool dispatchSifCmdImport(uint16_t ordinal, IopCpuState &cpu);
        [[nodiscard]] bool dispatchMbxImport(uint16_t ordinal, IopCpuState &cpu); // [KimiKiss] thmsgbx
        [[nodiscard]] bool handleEeSifCommand(uint32_t commandId,
                                              const uint8_t *packet,
                                              uint32_t packetSize,
                                              const uint8_t *extra,
                                              uint32_t extraSize,
                                              uint32_t extraDestination,
                                              IopGuestExecutor &executor); // [KimiKiss] EE -> IOP SIF
        [[nodiscard]] RpcResult handleRpc(const RpcRequest &request, IopGuestExecutor &executor);
        void onSifTransfer(const SifTransfer &transfer);
        void removeServersInRange(uint32_t base, uint32_t size);

        [[nodiscard]] bool hasServer(uint32_t sid) const noexcept;
        [[nodiscard]] size_t serverCount() const noexcept { return m_servers.size(); }

    private:
        struct RpcServer
        {
            uint32_t sid = 0;
            uint32_t serverData = 0;
            uint32_t function = 0;
            uint32_t gp = 0;
            uint32_t buffer = 0;
            uint32_t callback = 0;
            uint32_t callbackBuffer = 0;
            uint32_t queue = 0;
        };

        IopHost &m_host;
        IopMemory &m_memory;
        IopKernel &m_kernel;
        std::unordered_map<uint32_t, RpcServer> m_servers;
        std::array<uint32_t, 32> m_sregs{}; // [KimiKiss] IOP-side sifcmd software registers

        struct Mailbox // [KimiKiss] thmsgbx
        {
            uint32_t attr = 0;
            uint32_t option = 0;
            std::deque<uint32_t> messages;
        };
        std::unordered_map<int, Mailbox> m_mailboxes;
        int m_nextMbxId = 1;

        struct SifCmdHandler // [KimiKiss] EE -> IOP sifcmd handlers
        {
            uint32_t function = 0;
            uint32_t arg = 0;
            uint32_t gp = 0;
        };
        std::unordered_map<uint32_t, SifCmdHandler> m_sifHandlers;
        uint32_t m_sifPacketScratch = 0;

        uint32_t m_nextDmaId = 1u;
        bool m_sifInitialized = false;
    };
}
