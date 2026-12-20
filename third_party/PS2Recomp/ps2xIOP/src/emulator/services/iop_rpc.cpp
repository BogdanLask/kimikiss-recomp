#include "iop_rpc.h"

#include "../core/iop_cpu.h"
#include "../core/iop_kernel.h"
#include "../core/iop_memory.h"
#include "ps2x/iop/iop_host.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <vector>

namespace ps2x::iop::detail
{
    IopRpcBridge::IopRpcBridge(IopHost &host, IopMemory &memory, IopKernel &kernel) noexcept
        : m_host(host), m_memory(memory), m_kernel(kernel)
    {
    }

    void IopRpcBridge::reset()
    {
        m_servers.clear();
        m_nextDmaId = 1u;
        m_sifInitialized = false;
    }

    bool IopRpcBridge::dispatchSifManImport(uint16_t ordinal, IopCpuState &cpu)
    {
        const auto setV0 = [&](uint32_t value)
        {
            cpu.gpr[2] = value;
        };
        switch (ordinal)
        {
        case 4: // sceSifDma2Init
        case 5: // sceSifInit
            m_sifInitialized = true;
            setV0(0u);
            return true;
        case 7: // sceSifSetDma
        {
            constexpr uint32_t kDescriptorSize = 16u;
            constexpr uint32_t kMaxDescriptors = 32u;
            const uint32_t descriptorAddress = cpu.gpr[4];
            const uint32_t descriptorCount = cpu.gpr[5];
            if (descriptorAddress == 0u || descriptorCount == 0u || descriptorCount > kMaxDescriptors)
            {
                setV0(0u);
                return true;
            }

            struct PendingTransfer
            {
                uint32_t source = 0u;
                uint32_t destination = 0u;
                uint32_t size = 0u;
            };

            std::array<uint32_t, kMaxDescriptors * 4u> descriptorWords{};
            const size_t descriptorBytes = static_cast<size_t>(descriptorCount) * kDescriptorSize;
            if (!m_memory.readRam(descriptorAddress, descriptorWords.data(), descriptorBytes))
            {
                setV0(0u);
                return true;
            }

            std::array<PendingTransfer, kMaxDescriptors> pending{};
            uint32_t pendingCount = 0u;
            uint32_t largestTransfer = 0u;
            for (uint32_t i = 0u; i < descriptorCount; ++i)
            {
                const uint32_t source = descriptorWords[i * 4u + 0u];
                const uint32_t destination = descriptorWords[i * 4u + 1u];
                const int32_t signedSize = static_cast<int32_t>(descriptorWords[i * 4u + 2u]);
                if (signedSize <= 0)
                    continue;

                const uint32_t size = static_cast<uint32_t>(signedSize);
                if (!m_memory.ownsRamRange(source, size))
                {
                    setV0(0u);
                    return true;
                }
                pending[pendingCount++] = {source, destination, size};
                largestTransfer = std::max(largestTransfer, size);
            }

            // IOP-side sceSifSetDma sends IOP RAM to the EE. Validate all EE
            // destinations before committing any write so a bad chain cannot
            // partially update guest memory, but maybe we could skip this check if we trust the EE-side SIF driver to validate the chain ?!
            // TODO check later
            std::vector<uint8_t> scratch(largestTransfer);
            for (uint32_t i = 0u; i < pendingCount; ++i)
            {
                const PendingTransfer &transfer = pending[i];
                if (!m_host.readGuest(transfer.destination, scratch.data(), transfer.size))
                {
                    setV0(0u);
                    return true;
                }
            }

            for (uint32_t i = 0u; i < pendingCount; ++i)
            {
                const PendingTransfer &transfer = pending[i];
                if (!m_memory.readRam(transfer.source, scratch.data(), transfer.size) || !m_host.writeGuest(transfer.destination, scratch.data(), transfer.size))
                {
                    setV0(0u);
                    return true;
                }
            }

            const uint32_t dmaId = m_nextDmaId++;
            if (m_nextDmaId == 0u || m_nextDmaId > static_cast<uint32_t>(std::numeric_limits<int32_t>::max()))
            {
                m_nextDmaId = 1u;
            }
            setV0(dmaId);
            return true;
        }
        case 8: // sceSifDmaStat
            setV0(0xFFFFFFFFu);
            return true;
        case 29: // sceSifCheckInit
            setV0(m_sifInitialized ? 1u : 0u);
            return true;
        default:
            setV0(0u);
            return true;
        }
    }

    bool IopRpcBridge::dispatchSifCmdImport(uint16_t ordinal, IopCpuState &cpu)
    {
        const auto setV0 = [&](uint32_t value)
        {
            cpu.gpr[2] = value;
        };
        switch (ordinal)
        {
        case 4:  // sceSifInitCmd
        case 5:  // sceSifExitCmd
            m_sifInitialized = true;
            m_sregs[0] = 1u; // SIF_SREG_RPCINIT
            setV0(0);
            return true;
        case 6: // sceSifGetSreg
        {
            const uint32_t index = cpu.gpr[4];
            setV0(index < m_sregs.size() ? m_sregs[index] : 0u);
            return true;
        }
        case 7: // sceSifSetSreg
        {
            const uint32_t index = cpu.gpr[4];
            const uint32_t value = cpu.gpr[5];
            if (index < m_sregs.size())
                m_sregs[index] = value;
            setV0(0);
            return true;
        }
        case 8:
        case 9:
            setV0(0);
            return true;
        case 10: // sceSifAddCmdHandler
        {
            const uint32_t cid = cpu.gpr[4];
            const uint32_t function = cpu.gpr[5];
            const uint32_t arg = cpu.gpr[6];
            const uint32_t gp = cpu.gpr[28];
            if (function != 0u)
            {
                m_sifHandlers[cid] = SifCmdHandler{function, arg, gp};
            }
            setV0(0);
            return true;
        }
        case 11: // sceSifRemoveCmdHandler
        {
            m_sifHandlers.erase(cpu.gpr[4]);
            setV0(0);
            return true;
        }
        case 14: // InitRpc
        case 15:
        case 16:
            m_sifInitialized = true;
            setV0(0);
            return true;
        case 12: // sceSifSendCmd
        case 13: // isceSifSendCmd
        {
            constexpr uint32_t kHeaderSize = 16u;
            constexpr uint32_t kMaxPacketSize = 112u;
            const uint32_t commandId = cpu.gpr[4];
            const uint32_t packetAddress = cpu.gpr[5];
            const uint32_t packetSize = cpu.gpr[6];
            const uint32_t extraSource = cpu.gpr[7];
            const uint32_t stackPointer = cpu.gpr[29];
            const uint32_t extraDestination = m_memory.read32(stackPointer + 16u);
            const int32_t signedExtraSize = static_cast<int32_t>(m_memory.read32(stackPointer + 20u));

            if (packetAddress == 0u || packetSize < kHeaderSize || packetSize > kMaxPacketSize ||
                !m_memory.ownsRamRange(packetAddress, packetSize))
            {
                setV0(0u);
                return true;
            }

            std::array<uint8_t, kMaxPacketSize> packet{};
            if (!m_memory.readRam(packetAddress, packet.data(), packetSize))
            {
                setV0(0u);
                return true;
            }

            uint32_t extraSize = 0u;
            if (signedExtraSize > 0)
            {
                extraSize = static_cast<uint32_t>(signedExtraSize);
                if (extraSource == 0u || extraDestination == 0u ||
                    !m_memory.ownsRamRange(extraSource, extraSize) ||
                    !m_host.writeGuest(extraDestination, m_memory.ram().data() + IopMemory::physicalAddress(extraSource), extraSize))
                {
                    setV0(0u);
                    return true;
                }
            }

            // [KimiKiss] IOP-side MSIFRPC/libsd initialization sends SET_SREG
            // through sifcmd and then polls sceSifGetSreg(1). Apply the command
            // to the local IOP sreg file before it is handed to the EE.
            if (commandId == 0x80000001u && packetSize >= 24u)
            {
                uint32_t index = 0u;
                uint32_t value = 0u;
                std::memcpy(&index, packet.data() + 16u, sizeof(index));
                std::memcpy(&value, packet.data() + 20u, sizeof(value));
                if (index < m_sregs.size())
                {
                    m_sregs[index] = value;
                }
            }
            else if (commandId == 0x80000002u)
            {
                m_sregs[0] = 1u;
                m_sifInitialized = true;
            }

            const uint32_t sizeWord = packetSize | (extraSize << 8u);
            std::memcpy(packet.data() + 0u, &sizeWord, sizeof(sizeWord));
            std::memcpy(packet.data() + 4u, &extraDestination, sizeof(extraDestination));
            std::memcpy(packet.data() + 8u, &commandId, sizeof(commandId));

            if (!m_host.sendSifCommand(commandId, packet.data(), packetSize))
            {
                // A command without an EE handler is still a completed DMA on  real hardware. Only malformed packets fail above.
            }

            const uint32_t dmaId = m_nextDmaId++;
            if (m_nextDmaId == 0u || m_nextDmaId > static_cast<uint32_t>(std::numeric_limits<int32_t>::max()))
                m_nextDmaId = 1u;
            setV0(dmaId);
            return true;
        }
        case 17: // sceSifRegisterRpc
        {
            RpcServer server;
            server.serverData = cpu.gpr[4];
            server.sid = cpu.gpr[5];
            server.function = cpu.gpr[6];
            server.gp = cpu.gpr[28];
            server.buffer = cpu.gpr[7];
            const uint32_t stackPointer = cpu.gpr[29];
            server.callback = m_memory.read32(stackPointer + 16u);
            server.callbackBuffer = m_memory.read32(stackPointer + 20u);
            server.queue = m_memory.read32(stackPointer + 24u);
            m_servers[server.sid] = server;
            // [kimikiss-recomp] Opt-in SID registration trace.
            static const bool traceSid = std::getenv("PS2X_TRACE_IOP_RPC") != nullptr;
            if (traceSid)
            {
                std::fprintf(stderr, "[iop-rpc] register sid=0x%08X func=0x%08X data=0x%08X buf=0x%08X\n",
                             server.sid, server.function, server.serverData, server.buffer);
            }
            if (server.serverData != 0u)
            {
                m_memory.write32(server.serverData + 0x20u, server.sid);
                m_memory.write32(server.serverData + 0x28u, server.function);
                m_memory.write32(server.serverData + 0x2Cu, server.buffer);
            }
            setV0(server.serverData);
            return true;
        }
        case 18:
            setV0(0);
            return true;
        case 19: // SetRpcQueue
            setV0(cpu.gpr[4]);
            return true;
        case 20:
        case 21:
            setV0(0);
            return true;
        case 22: // RpcLoop
            m_kernel.sleepCurrent(cpu);
            setV0(0);
            return true;
        case 23:
            setV0(0);
            return true;
        case 24: // RemoveRpc
        {
            const uint32_t serverData = cpu.gpr[4];
            for (auto server = m_servers.begin(); server != m_servers.end(); ++server)
            {
                if (server->second.serverData == serverData)
                {
                    m_servers.erase(server);
                    break;
                }
            }
            setV0(0);
            return true;
        }
        case 25:
        case 26:
        case 27:
        case 28:
        case 29:
            setV0(0);
            return true;
        default:
            return false;
        }
    }

    bool IopRpcBridge::dispatchMbxImport(uint16_t ordinal, IopCpuState &cpu)
    {
        const auto setV0 = [&](uint32_t value)
        {
            cpu.gpr[2] = value;
        };

        switch (ordinal)
        {
        case 4: // CreateMbx(iop_mbx_t *mbx)
        {
            const uint32_t param = cpu.gpr[4];
            if (param == 0u)
            {
                setV0(static_cast<uint32_t>(-1));
                return true;
            }

            const uint32_t attr = m_memory.read32(param);
            const uint32_t option = m_memory.read32(param + 4u);
            if ((attr & ~0x5u) != 0u) // MBA_THPRI | MBA_MSPRI
            {
                setV0(static_cast<uint32_t>(-1));
                return true;
            }

            const int id = m_nextMbxId++;
            m_mailboxes[id] = Mailbox{attr, option, {}};
            setV0(static_cast<uint32_t>(id));
            return true;
        }
        case 5: // DeleteMbx
        {
            const int id = static_cast<int>(cpu.gpr[4]);
            m_mailboxes.erase(id);
            setV0(0);
            return true;
        }
        case 6: // SendMbx
        case 7: // iSendMbx
        {
            const int id = static_cast<int>(cpu.gpr[4]);
            const uint32_t message = cpu.gpr[5];
            auto it = m_mailboxes.find(id);
            if (it == m_mailboxes.end())
            {
                setV0(static_cast<uint32_t>(-1));
                return true;
            }

            if (IopThread *waiter = m_kernel.findMbxWaiter(id))
            {
                m_memory.write32(waiter->waitMbxDest, message);
                waiter->state = IopThreadState::Ready;
                waiter->waitMbxId = 0;
                waiter->waitMbxDest = 0;
            }
            else
            {
                it->second.messages.push_back(message);
            }

            setV0(0);
            return true;
        }
        case 8: // ReceiveMbx
        {
            const uint32_t messageOut = cpu.gpr[4];
            const int id = static_cast<int>(cpu.gpr[5]);
            auto it = m_mailboxes.find(id);
            if (it == m_mailboxes.end())
            {
                setV0(static_cast<uint32_t>(-1));
                return true;
            }

            if (!it->second.messages.empty())
            {
                const uint32_t message = it->second.messages.front();
                it->second.messages.pop_front();
                m_memory.write32(messageOut, message);
                setV0(0);
            }
            else if (IopThread *current = m_kernel.currentThread())
            {
                current->state = IopThreadState::Mailbox;
                current->waitMbxId = id;
                current->waitMbxDest = messageOut;
                cpu.yielded = true;
                setV0(0);
            }
            else
            {
                setV0(static_cast<uint32_t>(-1));
            }
            return true;
        }
        case 9: // PollMbx
        {
            const uint32_t messageOut = cpu.gpr[4];
            const int id = static_cast<int>(cpu.gpr[5]);
            auto it = m_mailboxes.find(id);
            if (it == m_mailboxes.end() || it->second.messages.empty())
            {
                setV0(static_cast<uint32_t>(-1));
                return true;
            }

            const uint32_t message = it->second.messages.front();
            it->second.messages.pop_front();
            m_memory.write32(messageOut, message);
            setV0(0);
            return true;
        }
        case 11: // ReferMbxStatus
        case 12: // iReferMbxStatus
        {
            const int id = static_cast<int>(cpu.gpr[4]);
            const uint32_t info = cpu.gpr[5];
            auto it = m_mailboxes.find(id);
            if (it == m_mailboxes.end())
            {
                setV0(static_cast<uint32_t>(-1));
                return true;
            }

            m_memory.write32(info + 0u, it->second.attr);
            m_memory.write32(info + 4u, it->second.option);
            m_memory.write32(info + 8u, 0u);
            m_memory.write32(info + 12u, static_cast<uint32_t>(it->second.messages.size()));
            m_memory.write32(info + 16u, it->second.messages.empty() ? 0u : it->second.messages.front());
            m_memory.write32(info + 20u, 0u);
            m_memory.write32(info + 24u, 0u);
            setV0(0);
            return true;
        }
        default:
            setV0(0);
            return true;
        }
    }

    bool IopRpcBridge::handleEeSifCommand(uint32_t commandId,
                                          const uint8_t *packet,
                                          uint32_t packetSize,
                                          const uint8_t *extra,
                                          uint32_t extraSize,
                                          uint32_t extraDestination,
                                          IopGuestExecutor &executor)
    {
        const auto handlerIt = m_sifHandlers.find(commandId);
        if (handlerIt == m_sifHandlers.end() || handlerIt->second.function == 0u)
        {
            return false;
        }

        if (packet == nullptr || packetSize == 0u || packetSize > 256u)
        {
            return false;
        }

        if (m_sifPacketScratch == 0u)
        {
            m_sifPacketScratch = m_memory.allocate(256u, 16u);
            if (m_sifPacketScratch == 0u)
            {
                return false;
            }
        }

        if (!m_memory.writeRam(m_sifPacketScratch, packet, packetSize))
        {
            return false;
        }

        if (extra != nullptr && extraSize != 0u && extraDestination != 0u)
        {
            if (!m_memory.writeRam(extraDestination, extra, extraSize))
            {
                return false;
            }
        }

        const SifCmdHandler &handler = handlerIt->second;
        (void)executor.executeGuestFunction(handler.function,
                                            m_sifPacketScratch,
                                            handler.arg,
                                            0u,
                                            0u,
                                            handler.gp);
        return true;
    }

    RpcResult IopRpcBridge::handleRpc(const RpcRequest &request, IopGuestExecutor &executor)
    {
        RpcResult result{};
        const auto serverIt = m_servers.find(request.sid);
        if (serverIt == m_servers.end() || serverIt->second.function == 0u)
            return result;

        RpcServer &server = serverIt->second;
        if (request.send.size != 0u && server.buffer != 0u)
        {
            const uint32_t copySize = std::min<uint32_t>(request.send.size, IopMemory::RamSize - std::min(server.buffer, IopMemory::RamSize));
            if (copySize != 0u)
            {
                std::vector<uint8_t> payload(copySize);
                if (m_host.readGuest(request.send.address, payload.data(), payload.size()))
                    (void)m_memory.writeRam(server.buffer, payload.data(), payload.size());
            }
        }

        uint32_t returnPointer = executor.executeGuestFunction(server.function,
                                                               request.function,
                                                               server.buffer,
                                                               request.send.size,
                                                               0u,
                                                               server.gp);
        if (returnPointer == 0u)
            returnPointer = server.buffer;
        if (request.receive.address != 0u && request.receive.size != 0u && returnPointer != 0u)
        {
            const uint32_t physical = IopMemory::physicalAddress(returnPointer);
            if (physical < IopMemory::RamSize)
            {
                const uint32_t copySize = std::min<uint32_t>(request.receive.size, IopMemory::RamSize - physical);
                (void)m_host.writeGuest(request.receive.address, m_memory.ram().data() + physical, copySize);
                if (copySize < request.receive.size)
                    (void)m_host.zeroGuest(request.receive.address + copySize, request.receive.size - copySize);
            }
        }

        result.handled = true;
        result.resultAddress = request.receive.address;
        result.serverDispatchPolicy = ServerDispatchPolicy::Suppress;
        result.signalNowaitCompletion = true;
        result.signalCompletion = true;
        return result;
    }

    void IopRpcBridge::onSifTransfer(const SifTransfer &transfer)
    {
        // The EE SIF transport owns the actual directional memory movement.
        // Services still receive both phases through IopSubsystem, but mirroring
        // IOP bytes through an equal-numbered EE address would alias two distinct
        // PS2 address spaces and can overwrite live game data.
        (void)transfer;
    }

    void IopRpcBridge::removeServersInRange(uint32_t base, uint32_t size)
    {
        for (auto server = m_servers.begin(); server != m_servers.end();)
        {
            const uint32_t function = IopMemory::physicalAddress(server->second.function);
            if (function >= base && function < base + size)
                server = m_servers.erase(server);
            else
                ++server;
        }
    }

    bool IopRpcBridge::hasServer(uint32_t sid) const noexcept
    {
        const auto server = m_servers.find(sid);
        return server != m_servers.end() && server->second.function != 0u;
    }
}
