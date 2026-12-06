#include "Tracker.h"

#include <algorithm>
#include <cstdlib>

namespace Rezz
{
	namespace
	{
		constexpr uint64_t kRecentWindowMs = 10 * 1000;

		struct Window { int64_t From; int64_t Expected; int64_t To; };

		bool IsValidGroup(ReviveGroup aGroup)
		{
			return static_cast<uint8_t>(aGroup) < static_cast<uint8_t>(ReviveGroup::Count);
		}

		Window ReviveWindow(uint32_t aSkillId)
		{
			switch (aSkillId)
			{
			case 10244: return { -150, 0, 450 };
			case 14419: return { -450, -70, 300 };
			case 12601:
			case 69336: return { -450, -115, 150 };
			default:    return { -600, 0, 600 };
			}
		}
	}

	void Tracker::SetOrder(std::vector<std::string> aAccounts)
	{
		std::vector<std::string> cleaned;
		cleaned.reserve(aAccounts.size());
		for (std::string& account : aAccounts)
		{
			if (account.empty()) { continue; }
			if (std::find(cleaned.begin(), cleaned.end(), account) != cleaned.end()) { continue; }
			cleaned.push_back(std::move(account));
		}
		if (cleaned != m_Order)
		{
			m_LastOrderedUser.clear();
			ClearPendingCastTurns();
		}
		m_Order = std::move(cleaned);
	}

	bool Tracker::RemoveFromOrder(const std::string& aAccount)
	{
		auto it = std::find(m_Order.begin(), m_Order.end(), aAccount);
		if (it == m_Order.end()) { return false; }

		if (aAccount == m_LastOrderedUser)
		{
			m_LastOrderedUser = it == m_Order.begin() ? std::string() : *(it - 1);
		}
		m_Order.erase(it);
		return true;
	}

	void Tracker::InsertIntoOrder(size_t aIndex, const std::string& aAccount)
	{
		if (aAccount.empty()) { return; }
		if (std::find(m_Order.begin(), m_Order.end(), aAccount) != m_Order.end()) { return; }
		m_Order.insert(m_Order.begin() + static_cast<std::ptrdiff_t>(std::min(aIndex, m_Order.size())), aAccount);
	}

	void Tracker::ResetRotation()
	{
		m_LastOrderedUser.clear();
		ClearPendingCastTurns();
	}

	void Tracker::SetLastOrderedUser(const std::string& aAccount)
	{
		if (!aAccount.empty() && std::find(m_Order.begin(), m_Order.end(), aAccount) == m_Order.end()) { return; }
		m_LastOrderedUser = aAccount;
		ClearPendingCastTurns();
	}

	void Tracker::ClearPendingCastTurns()
	{
		for (auto& [account, player] : m_Players)
		{
			for (SkillStatus& skill : player.Skills)
			{
				skill.CastStartedUp = false;
				skill.LastCancelWasUp = false;
			}
		}
	}

	void Tracker::CancelActiveCasts(PlayerStatus& aPlayer, uint64_t aTimeMs)
	{
		for (SkillStatus& skill : aPlayer.Skills)
		{
			if (skill.State == SkillState::Casting)
			{
				// Keep CastStartMs / CastStartedUp so a same-tick ANIMATIONSTOP still knows the cast began on-turn.
				skill.State = skill.ReadyAtMs > aTimeMs ? SkillState::Cooldown : SkillState::Ready;
			}
		}
	}

	PlayerStatus& Tracker::GetPlayer(const std::string& aAccount)
	{
		PlayerStatus& player = m_Players[aAccount];
		if (player.Account.empty()) { player.Account = aAccount; }
		return player;
	}

	SkillStatus& Tracker::GetSkill(PlayerStatus& aPlayer, ReviveGroup aGroup)
	{
		for (SkillStatus& skill : aPlayer.Skills)
		{
			if (skill.Group == aGroup) { return skill; }
		}
		SkillStatus& skill = aPlayer.Skills.emplace_back();
		skill.Group = aGroup;
		return skill;
	}

	const PlayerStatus* Tracker::FindPlayer(const std::string& aAccount) const
	{
		auto it = m_Players.find(aAccount);
		return it == m_Players.end() ? nullptr : &it->second;
	}

	bool Tracker::IsRecentlyUsed(uint64_t aTimeMs, const std::string& aAccount, ReviveGroup aGroup) const
	{
		const PlayerStatus* player = FindPlayer(aAccount);
		if (player == nullptr) { return false; }
		for (const SkillStatus& skill : player->Skills)
		{
			if (skill.Group == aGroup && skill.State != SkillState::Ready && skill.LastUsedMs != 0)
			{
				bool withinWindow = aTimeMs >= skill.LastUsedMs
					? (aTimeMs - skill.LastUsedMs < kAlreadyCountedMs)
					: (skill.LastUsedMs - aTimeMs <= kAlreadyCountedBackMs);
				if (withinWindow) { return true; }
			}
		}
		return false;
	}

	bool Tracker::IsCastInTurn(uint64_t aTimeMs, const std::string& aAccount, ReviveGroup aGroup) const
	{
		if (aAccount.empty() || std::find(m_Order.begin(), m_Order.end(), aAccount) == m_Order.end())
		{
			return false;
		}
		const PlayerStatus* player = FindPlayer(aAccount);
		if (player != nullptr)
		{
			for (const SkillStatus& skill : player->Skills)
			{
				if (skill.Group != aGroup) { continue; }
				if (skill.CastStartedUp && skill.CastStartMs != 0)
				{
					bool recentStart = aTimeMs >= skill.CastStartMs
						? (aTimeMs - skill.CastStartMs <= kStuckCastMs)
						: (skill.CastStartMs - aTimeMs <= kAlreadyCountedBackMs);
					if (recentStart) { return true; }
				}
				if (skill.LastCancelWasUp && skill.LastCancelMs != 0 &&
					aTimeMs >= skill.LastCancelMs && aTimeMs - skill.LastCancelMs <= kFalseCancelWindowMs)
				{
					return true;
				}
			}
		}

		TurnView before = GetTurn(aTimeMs);
		if (before.UpIndex >= 0 && before.Rows[before.UpIndex].Account == aAccount) { return true; }

		// If the caster is still marked Downed/Dead (either downed on the same tick the cast landed,
		// or a missed CHANGEUP before a dropped ANIMATIONSTART), check if nobody ahead of them was ready.
		if (player != nullptr && !player->Away && player->Life != LifeState::Alive)
		{
			int count = static_cast<int>(before.Rows.size());
			auto last = std::find(m_Order.begin(), m_Order.end(), m_LastOrderedUser);
			int start = last == m_Order.end() ? 0 : static_cast<int>(last - m_Order.begin()) + 1;
			for (int i = 0; i < count; i++)
			{
				const OrderRow& row = before.Rows[(start + i) % count];
				if (row.Account == aAccount) { return true; }
				if (row.Status == Eligibility::Ready || row.Status == Eligibility::Casting) { return false; }
			}
		}
		return false;
	}

	void Tracker::OnCastStart(uint64_t aTimeMs, const std::string& aAccount, uint32_t aSkillId)
	{
		const ReviveSkill* info = FindReviveSkill(aSkillId);
		if (info == nullptr || !info->IsPlayerCast || aAccount.empty()) { return; }

		// Guard against delayed or duplicate ANIMATIONSTART arriving after ANIMATIONSTOP/MarkUsed.
		if (IsRecentlyUsed(aTimeMs, aAccount, info->Group)) { return; }

		PlayerStatus& player = GetPlayer(aAccount);
		SkillStatus& skill = GetSkill(player, info->Group);
		if (skill.State == SkillState::Cooldown && skill.LastUsedMs != 0 && aTimeMs <= skill.LastUsedMs)
		{
			return;
		}
		if (player.Life != LifeState::Alive) { player.Life = LifeState::Alive; player.LifeSinceMs = aTimeMs; }
		if (skill.State == SkillState::Cooldown && aTimeMs + kRecastSlackMs < skill.ReadyAtMs)
		{
			skill.EarlyRecasts++;
		}
		skill.State = SkillState::Casting;
		skill.CastStartMs = aTimeMs;
		skill.Confirmed = true;
		skill.LastCancelMs = 0;
		skill.LastCancelWasUp = false;
		skill.CastStartedUp = false;
		if (std::find(m_Order.begin(), m_Order.end(), aAccount) != m_Order.end())
		{
			TurnView now = GetTurn(aTimeMs);
			skill.CastStartedUp = now.UpIndex >= 0 && now.Rows[now.UpIndex].Account == aAccount;
		}
	}

	void Tracker::OnCastStop(uint64_t aTimeMs, const std::string& aAccount, uint32_t aSkillId, uint8_t aStopReason, int32_t aBaseMs, int32_t aScaledMs, uint8_t aActivation)
	{
		const ReviveSkill* info = FindReviveSkill(aSkillId);
		if (info == nullptr || !info->IsPlayerCast || aAccount.empty()) { return; }

		// If a secondary trigger (e.g. 69381 summon buff, signet passive strip, or manual hotkey) already
		// counted this cast, do not double-count or overwrite the cooldown.
		if (IsRecentlyUsed(aTimeMs, aAccount, info->Group)) { return; }

		PlayerStatus& player = GetPlayer(aAccount);
		SkillStatus& skill = GetSkill(player, info->Group);
		const uint64_t rechargeMs = static_cast<uint64_t>(GetGroupInfo(info->Group).WvwRechargeS) * 1000ull;
		if (!CountsAsUsed(*info, aStopReason, aBaseMs, aScaledMs, aActivation))
		{
			skill.Cancels++;
			skill.LastCancelMs = aTimeMs;
			skill.LastCancelWasUp = skill.CastStartedUp;
			// Full Alacrity reduces recharge to 80%; if the game allowed a real cast start at >= 75% of base
			// cooldown and the player cancelled it, the skill is ready rather than back on leftover estimate.
			bool recentCast = skill.State == SkillState::Casting ||
				(skill.CastStartMs > skill.LastUsedMs && aTimeMs >= skill.CastStartMs && aTimeMs - skill.CastStartMs <= kStuckCastMs);
			bool alacrityReady = recentCast && skill.LastUsedMs != 0 &&
				skill.CastStartMs >= skill.LastUsedMs + (rechargeMs * 3) / 4;
			if (skill.State == SkillState::Ready || alacrityReady || skill.ReadyAtMs <= aTimeMs)
			{
				skill.State = SkillState::Ready;
				if (alacrityReady) { skill.ReadyAtMs = aTimeMs; }
			}
			else
			{
				skill.State = SkillState::Cooldown;
			}
			skill.CastStartedUp = false;
			return;
		}

		// Stale Downed/Dead (> 2 s old) means we missed CHANGEUP; preserve brand-new same-tick downs.
		if (player.Life != LifeState::Alive && aTimeMs > player.LifeSinceMs + kSameTickDownMs)
		{
			player.Life = LifeState::Alive;
			player.LifeSinceMs = aTimeMs;
		}

		bool wasUp = IsCastInTurn(aTimeMs, aAccount, info->Group);

		skill.Uses++;
		skill.Confirmed = true;
		skill.LastUsedMs = aTimeMs;
		skill.ReadyAtMs = aTimeMs + rechargeMs;
		skill.State = SkillState::Cooldown;
		skill.LastRevived = 0;
		skill.CastStartedUp = false;
		skill.LastCancelMs = 0;
		skill.LastCancelWasUp = false;

		if (wasUp)
		{
			m_LastOrderedUser = aAccount;
			ClearPendingCastTurns();
		}

		if (info->Group != ReviveGroup::SpiritOfNature) { AddRevive(aTimeMs, aAccount, *info); }
	}

	bool Tracker::MarkUsed(uint64_t aTimeMs, const std::string& aAccount, ReviveGroup aGroup)
	{
		if (aAccount.empty() || !IsValidGroup(aGroup)) { return false; }
		if (IsRecentlyUsed(aTimeMs, aAccount, aGroup)) { return false; }

		PlayerStatus& player = GetPlayer(aAccount);
		if (player.Life != LifeState::Alive && aTimeMs > player.LifeSinceMs + kSameTickDownMs)
		{
			player.Life = LifeState::Alive;
			player.LifeSinceMs = aTimeMs;
		}
		SkillStatus& skill = GetSkill(player, aGroup);

		bool wasUp = IsCastInTurn(aTimeMs, aAccount, aGroup);
		// Undo a false cancel recorded just moments ago when the revive effect still landed.
		if (skill.LastCancelMs != 0 && aTimeMs >= skill.LastCancelMs &&
			aTimeMs - skill.LastCancelMs <= kFalseCancelWindowMs && skill.Cancels > 0)
		{
			skill.Cancels--;
		}
		skill.Uses++;
		skill.Confirmed = true;
		skill.LastUsedMs = aTimeMs;
		skill.ReadyAtMs = aTimeMs + static_cast<uint64_t>(GetGroupInfo(aGroup).WvwRechargeS) * 1000ull;
		skill.State = SkillState::Cooldown;
		skill.LastRevived = 0;
		skill.CastStartedUp = false;
		skill.LastCancelMs = 0;
		skill.LastCancelWasUp = false;
		if (wasUp)
		{
			m_LastOrderedUser = aAccount;
			ClearPendingCastTurns();
		}

		if (aGroup != ReviveGroup::SpiritOfNature)
		{
			if (const ReviveSkill* primary = PrimarySkillForGroup(aGroup))
			{
				AddRevive(aTimeMs, aAccount, *primary);
			}
		}
		return true;
	}

	void Tracker::OnOwnedEffect(uint64_t aTimeMs, const std::string& aOwnerAccount, uint32_t aSkillId)
	{
		const ReviveSkill* info = FindReviveSkill(aSkillId);
		if (info == nullptr || info->IsPlayerCast || aOwnerAccount.empty()) { return; }
		AddRevive(aTimeMs, aOwnerAccount, *info);
	}

	void Tracker::OnLifeState(uint64_t aTimeMs, const std::string& aAccount, LifeState aState)
	{
		if (aAccount.empty()) { return; }
		PlayerStatus& player = GetPlayer(aAccount);
		bool revived = player.Life == LifeState::Downed && aState == LifeState::Alive;
		player.Life = aState;
		player.LifeSinceMs = aTimeMs;
		if (aState != LifeState::Alive) { CancelActiveCasts(player, aTimeMs); }
		if (!revived) { return; }

		Prune(aTimeMs);
		RecentUp& up = m_RecentUps.emplace_back(RecentUp{ aTimeMs, aAccount });

		RecentRevive* best = nullptr;
		int64_t bestDistance = 0;
		for (RecentRevive& revive : m_RecentRevives)
		{
			const ReviveSkill* info = FindReviveSkill(revive.SkillId);
			if (info == nullptr || revive.Attributed >= info->WvwTargets) { continue; }
			Window window = ReviveWindow(revive.SkillId);
			int64_t dt = static_cast<int64_t>(aTimeMs) - static_cast<int64_t>(revive.TimeMs);
			if (dt < window.From || dt > window.To) { continue; }
			int64_t distance = std::abs(dt - window.Expected);
			if (best == nullptr || distance < bestDistance) { best = &revive; bestDistance = distance; }
		}
		if (best)
		{
			Attribute(*best, aAccount);
			up.Attributed = true;
		}
	}

	void Tracker::OnActivity(uint64_t aTimeMs, const std::string& aAccount)
	{
		auto it = m_Players.find(aAccount);
		if (it == m_Players.end() || it->second.Life != LifeState::Dead) { return; }
		it->second.Life = LifeState::Alive;
		it->second.LifeSinceMs = aTimeMs;
	}

	void Tracker::SetAway(uint64_t aTimeMs, const std::string& aAccount, bool aAway)
	{
		if (aAccount.empty()) { return; }
		PlayerStatus& player = GetPlayer(aAccount);
		if (player.Away == aAway) { return; }
		player.Away = aAway;
		CancelActiveCasts(player, aTimeMs);
		if (!aAway)
		{
			player.Life = LifeState::Alive;
			player.LifeSinceMs = aTimeMs;
		}
	}

	void Tracker::MarkSeenSince(uint64_t aTimeMs, const std::string& aAccount)
	{
		if (aAccount.empty()) { return; }
		PlayerStatus& player = GetPlayer(aAccount);
		player.SeenSinceMs = aTimeMs;
		for (SkillStatus& skill : player.Skills) { skill.Confirmed = false; }
	}

	void Tracker::MarkSkillReady(uint64_t aTimeMs, const std::string& aAccount, ReviveGroup aGroup, bool aForce)
	{
		if (aAccount.empty() || !IsValidGroup(aGroup)) { return; }
		SkillStatus& skill = GetSkill(GetPlayer(aAccount), aGroup);
		skill.Confirmed = true;
		if (!aForce)
		{
			if (skill.State == SkillState::Casting) { return; }
			// One-way backup guard: passive signet buff events (CBTS_BUFFINITIAL, CBTS_BUFFACTIVE, or
			// Necromancer Signets of Suffering) must never roll back an active cooldown before ReadyAtMs.
			if (skill.State == SkillState::Cooldown && aTimeMs < skill.ReadyAtMs) { return; }
			skill.State = SkillState::Ready;
			skill.ReadyAtMs = aTimeMs;
			return;
		}

		bool undoRecentTurn = skill.State == SkillState::Cooldown && skill.LastUsedMs != 0 &&
			(aTimeMs >= skill.LastUsedMs
				? (aTimeMs - skill.LastUsedMs < kUndoTurnWindowMs)
				: (skill.LastUsedMs - aTimeMs <= kAlreadyCountedBackMs));
		skill.State = SkillState::Ready;
		skill.ReadyAtMs = aTimeMs;
		skill.LastUsedMs = 0;
		skill.CastStartMs = 0;
		skill.CastStartedUp = false;
		skill.LastCancelMs = 0;
		skill.LastCancelWasUp = false;

		if (undoRecentTurn && aAccount == m_LastOrderedUser)
		{
			auto it = std::find(m_Order.begin(), m_Order.end(), aAccount);
			if (it != m_Order.end())
			{
				m_LastOrderedUser = it == m_Order.begin() ? std::string() : *(it - 1);
				ClearPendingCastTurns();
			}
		}
	}

	void Tracker::ForgetSkills(const std::string& aAccount)
	{
		auto it = m_Players.find(aAccount);
		if (it != m_Players.end()) { it->second.Skills.clear(); }
	}

	void Tracker::AddRevive(uint64_t aTimeMs, const std::string& aAccount, const ReviveSkill& aSkill)
	{
		Prune(aTimeMs);
		RecentRevive& revive = m_RecentRevives.emplace_back(RecentRevive{ aTimeMs, aAccount, aSkill.Id, aSkill.Group });

		Window window = ReviveWindow(aSkill.Id);
		while (revive.Attributed < aSkill.WvwTargets)
		{
			RecentUp* best = nullptr;
			int64_t bestDistance = 0;
			for (RecentUp& up : m_RecentUps)
			{
				if (up.Attributed) { continue; }
				int64_t dt = static_cast<int64_t>(up.TimeMs) - static_cast<int64_t>(aTimeMs);
				if (dt < window.From || dt > window.To) { continue; }
				int64_t distance = std::abs(dt - window.Expected);
				if (best == nullptr || distance < bestDistance) { best = &up; bestDistance = distance; }
			}
			if (best == nullptr) { break; }
			Attribute(revive, best->Account);
			best->Attributed = true;
		}
	}

	void Tracker::Attribute(RecentRevive& aRevive, const std::string& aRevived)
	{
		aRevive.Attributed++;
		SkillStatus& skill = GetSkill(GetPlayer(aRevive.Account), aRevive.Group);
		skill.Revived++;
		skill.LastRevived++;
		constexpr size_t kKeepAttributions = 64;
		if (m_Attributions.size() < kKeepAttributions)
		{
			m_Attributions.push_back(Attribution{ aRevive.TimeMs, aRevive.Account, aRevived });
		}
	}

	void Tracker::Prune(uint64_t aTimeMs)
	{
		while (!m_RecentRevives.empty() && m_RecentRevives.front().TimeMs + kRecentWindowMs < aTimeMs) { m_RecentRevives.pop_front(); }
		while (!m_RecentUps.empty() && m_RecentUps.front().TimeMs + kRecentWindowMs < aTimeMs) { m_RecentUps.pop_front(); }
	}

	TurnView Tracker::GetTurn(uint64_t aNowMs) const
	{
		TurnView view;
		view.Rows.reserve(m_Order.size());

		for (const std::string& account : m_Order)
		{
			OrderRow& row = view.Rows.emplace_back();
			row.Account = account;
			row.Player = FindPlayer(account);
			row.IsLastUser = account == m_LastOrderedUser;
			if (row.Player == nullptr) { row.Unconfirmed = true; continue; }

			const PlayerStatus& player = *row.Player;
			if (player.Away) { row.Status = Eligibility::Away; continue; }
			bool staleDowned = player.Life == LifeState::Downed && aNowMs > player.LifeSinceMs + kStaleDownedMs;
			if (player.Life == LifeState::Dead) { row.Status = Eligibility::Dead; continue; }
			if (player.Life == LifeState::Downed && !staleDowned) { row.Status = Eligibility::Downed; continue; }

			// Each GW2 profession has at most one revive skill group. If a stale secondary entry ever
			// remains (e.g. missed profession swap), prefer any active cast or active cooldown over it.
			bool casting = false;
			bool confirmed = false;
			const SkillStatus* activeCooldown = nullptr;
			for (const SkillStatus& skill : player.Skills)
			{
				bool stuck = skill.State == SkillState::Casting && aNowMs > skill.CastStartMs + kStuckCastMs;
				confirmed = confirmed || skill.Confirmed;
				if (skill.State == SkillState::Casting && !stuck) { casting = true; }
				else if (skill.State != SkillState::Ready && skill.ReadyAtMs > aNowMs)
				{
					if (activeCooldown == nullptr || skill.LastUsedMs > activeCooldown->LastUsedMs ||
						(skill.LastUsedMs == activeCooldown->LastUsedMs && skill.ReadyAtMs < activeCooldown->ReadyAtMs))
					{
						activeCooldown = &skill;
					}
				}
			}
			if (casting) { row.Status = Eligibility::Casting; }
			else if (activeCooldown != nullptr)
			{
				row.Status = Eligibility::Cooldown;
				row.ReadyInMs = activeCooldown->ReadyAtMs - aNowMs;
				row.RechargeMs = static_cast<uint64_t>(GetGroupInfo(activeCooldown->Group).WvwRechargeS) * 1000ull;
			}
			else { row.Status = Eligibility::Ready; }
			row.Unconfirmed = row.Status == Eligibility::Ready && !confirmed &&
				(player.SeenSinceMs == 0 || aNowMs < player.SeenSinceMs + kConfirmAfterMs);
		}

		if (view.Rows.empty()) { return view; }

		int count = static_cast<int>(view.Rows.size());
		auto last = std::find(m_Order.begin(), m_Order.end(), m_LastOrderedUser);
		int start = last == m_Order.end() ? 0 : static_cast<int>(last - m_Order.begin()) + 1;
		for (int i = 0; i < count; i++)
		{
			int index = (start + i) % count;
			Eligibility status = view.Rows[index].Status;
			if (status != Eligibility::Ready && status != Eligibility::Casting) { continue; }
			if (view.UpIndex < 0)
			{
				view.UpIndex = index;
				view.Rows[index].IsUp = true;
				continue;
			}
			view.BackupIndex = index;
			return view;
		}
		if (view.UpIndex >= 0) { return view; }

		for (int i = 0; i < count; i++)
		{
			int index = (start + i) % count;
			const OrderRow& row = view.Rows[index];
			if (row.Status != Eligibility::Cooldown) { continue; }
			if (view.NextReadyIndex < 0 || row.ReadyInMs < view.Rows[view.NextReadyIndex].ReadyInMs) { view.NextReadyIndex = index; }
		}
		return view;
	}
}