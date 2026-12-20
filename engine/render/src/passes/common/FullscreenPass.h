#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>

#include "core/Error.h"
#include "render/graph/PassContext.h"
#include "render/graph/RenderGraphTypes.h"
#include "render/graph/SharedSamplerSlots.h"
#include "rhi/Binding.h"
#include "rhi/Handles.h"
#include "rhi/Sampler.h"
#include "rhi/Types.h"

namespace ar::render {

// Transactional single-sampler slot holder for passes that accept an explicit slot override,
// borrow from PassPrepareContext::sharedSamplers(), or register a standalone preset sampler.
// Mid-prepare failure automatically rolls back any newly registered sampler and preserves the
// previously committed binding untouched.
class PassSamplerSlot {
public:
    class Transaction {
    public:
        Transaction(const Transaction&) = delete;
        Transaction& operator=(const Transaction&) = delete;

        Transaction(Transaction&& other) noexcept
            : m_owner(other.m_owner), m_binding(other.m_binding), m_newOwned(other.m_newOwned),
              m_slot(other.m_slot), m_sharedEpoch(other.m_sharedEpoch),
              m_usesContextShared(other.m_usesContextShared),
              m_keepExistingOwned(other.m_keepExistingOwned), m_committed(other.m_committed) {
            other.m_committed = true;
            other.m_newOwned = {};
        }

        ~Transaction() {
            if (!m_committed && m_newOwned.valid() && m_binding != nullptr) {
                m_binding->unregister(m_newOwned);
            }
        }

        void commit() noexcept {
            if (m_committed) {
                return;
            }
            if (!m_keepExistingOwned && m_owner->m_owned.valid() && m_binding != nullptr) {
                if (m_binding->resolve(m_owner->m_owned).has_value()) {
                    m_binding->unregister(m_owner->m_owned);
                }
                m_owner->m_owned = {};
            }
            if (m_newOwned.valid()) {
                m_owner->m_owned = m_newOwned;
            }
            m_owner->m_slot = m_slot;
            m_owner->m_sharedEpoch = m_sharedEpoch;
            m_owner->m_usesContextShared = m_usesContextShared;
            m_committed = true;
        }

    private:
        friend class PassSamplerSlot;
        Transaction(
            PassSamplerSlot* owner,
            rhi::BindingSystem* binding,
            rhi::BindlessHandle newOwned,
            std::uint32_t slot,
            std::uint64_t sharedEpoch,
            bool usesContextShared,
            bool keepExistingOwned) noexcept
            : m_owner(owner), m_binding(binding), m_newOwned(newOwned), m_slot(slot),
              m_sharedEpoch(sharedEpoch), m_usesContextShared(usesContextShared),
              m_keepExistingOwned(keepExistingOwned) {}

        PassSamplerSlot* m_owner = nullptr;
        rhi::BindingSystem* m_binding = nullptr;
        rhi::BindlessHandle m_newOwned{};
        std::uint32_t m_slot = 0u;
        std::uint64_t m_sharedEpoch = 0u;
        bool m_usesContextShared = false;
        bool m_keepExistingOwned = false;
        bool m_committed = false;
    };

    [[nodiscard]] std::expected<Transaction, core::Error> stage(
        PassPrepareContext& ctx,
        std::string_view passName,
        rhi::SamplerPreset preset,
        std::uint32_t SharedSamplerSlots::* sharedMember,
        std::optional<std::uint32_t> explicitSlot = std::nullopt) {
        if (explicitSlot.has_value()) {
            if (*explicitSlot == 0u) {
                return std::unexpected(
                    core::Error{
                        core::ErrorCategory::InvalidArguments,
                        core::ErrorStage::Validation,
                        std::string(passName) + " shared sampler slot must be non-zero"});
            }
            return Transaction{this, &ctx.binding(), {}, *explicitSlot, 0u, false, false};
        }
        if (const auto* shared = ctx.sharedSamplers(); shared != nullptr && shared->valid()) {
            return Transaction{
                this,
                &ctx.binding(),
                {},
                (*shared).*sharedMember,
                shared->bindingEpoch,
                true,
                false};
        }
        if (m_owned.valid()) {
            return Transaction{this, &ctx.binding(), {}, m_slot, 0u, false, true};
        }
        const rhi::SamplerHandle handle = ctx.samplers().preset(preset);
        if (!handle.valid()) {
            return std::unexpected(
                core::Error{
                    core::ErrorCategory::InitializationFailed,
                    core::ErrorStage::Capability,
                    std::string(passName) + "::prepare failed to acquire sampler preset"});
        }
        auto reg = ctx.binding().registerSampler(handle);
        if (!reg) {
            return std::unexpected(std::move(reg.error()));
        }
        return Transaction{this, &ctx.binding(), reg->handle, reg->shaderIndex, 0u, false, false};
    }

    [[nodiscard]] std::expected<void, core::Error>
    validateEpoch(std::string_view passName, const SharedSamplerSlots& frameSamplers) const {
        if (m_usesContextShared && m_sharedEpoch != 0u &&
            frameSamplers.bindingEpoch != m_sharedEpoch) {
            return std::unexpected(
                core::Error{
                    core::ErrorCategory::InvalidState,
                    core::ErrorStage::Validation,
                    std::string(passName) +
                        " rejected stale or zero SharedSamplerSlots bindingEpoch"});
        }
        return {};
    }

    [[nodiscard]] std::uint32_t resolve(
        const SharedSamplerSlots& frameSamplers,
        std::uint32_t SharedSamplerSlots::* sharedMember) const noexcept {
        if (!m_usesContextShared) {
            return m_slot;
        }
        return frameSamplers.valid() ? (frameSamplers.*sharedMember) : m_slot;
    }

    [[nodiscard]] std::uint32_t slot() const noexcept {
        return m_slot;
    }
    [[nodiscard]] bool valid() const noexcept {
        return m_slot != 0u;
    }

    void release(rhi::BindingSystem& binding) noexcept {
        if (m_owned.valid()) {
            if (binding.resolve(m_owned).has_value()) {
                binding.unregister(m_owned);
            }
            m_owned = {};
        }
        m_slot = 0u;
        m_sharedEpoch = 0u;
        m_usesContextShared = false;
    }

private:
    rhi::BindlessHandle m_owned{};
    std::uint32_t m_slot = 0u;
    std::uint64_t m_sharedEpoch = 0u;
    bool m_usesContextShared = false;
};

} // namespace ar::render
