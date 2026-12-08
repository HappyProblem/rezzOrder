#include "Session.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <string_view>

#include "Share.h"

namespace Rezz
{
	namespace
	{
		constexpr uint64_t kSelfLeaveSlackMs = 3000;
		constexpr size_t   kMaxSeparateNotices = 3;
		constexpr uint8_t  CBTB_MANUAL = 3;
		constexpr uint8_t  IFF_FOE = 1;
		constexpr uint64_t kSquadFeedDelayMs = 2650;

		constexpr uint32_t kBoonSwiftness = 719;
		constexpr uint32_t kBoonFury = 725;
		constexpr uint32_t kBoonMight = 740;
		constexpr size_t   kMaxAliases = 4096;

		uint32_t GroupBit(ReviveGroup aGroup) { return 1u << static_cast<uint32_t>(aGroup); }

		bool IsValidInstanceId(uint16_t aInstId) { return aInstId != 0 && aInstId != 0xFFFF; }

		ReviveGroup FindSummonReviveGroupByName(const char* aName)
		{
			if (aName == nullptr || aName[0] == '\0') { return ReviveGroup::Count; }
			std::string_view name(aName);
			if (name.find("Battle Standard") != std::string_view::npos) { return ReviveGroup::BattleStandard; }
			if (name.find("Spirit of Nature") != std::string_view::npos ||
				name.find("Nature's Renewal") != std::string_view::npos)
			{
				return ReviveGroup::SpiritOfNature;
			}
			return ReviveGroup::Count;
		}

		bool LessNoCase(const std::string& aLeft, const std::string& aRight)
		{
			size_t shared = std::min(aLeft.size(), aRight.size());
			for (size_t i = 0; i < shared; i++)
			{
				unsigned char left = static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(aLeft[i])));
				unsigned char right = static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(aRight[i])));
				if (left != right) { return left < right; }
			}
			return aLeft.size() < aRight.size();
		}
	}

	bool IsReviveProfession(uint32_t aProfession)
	{
		switch (aProfession)
		{
		case 1:
		case 2:
		case 4:
		case 6:
		case 7:
		case 8:
			return true;
		default:
			return false;
		}
	}

	const char* ProfessionShortName(uint32_t aProfession)
	{
		static constexpr const char* names[] = { "???", "Guard", "War", "Engi", "Ranger", "Thief", "Ele", "Mes", "Necro", "Rev" };
		return aProfession < std::size(names) ? names[aProfession] : "???";
	}

	bool IsUsableCharacterName(const std::string& aName)
	{
		if (aName.empty()) { return false; }
		for (unsigned char c : aName) { if (std::isdigit(c)) { return false; } }

		static const char* kTiers[] = { "Bronze", "Silver", "Gold", "Platinum", "Mithril", "Diamond" };
		static const char* kRanks[] = { "Invader", "Assaulter", "Raider", "Recruit", "Scout", "Soldier",
			"Squire", "Footman", "Knight", "Major", "Colonel", "General", "Veteran", "Champion", "Legend",
			"Dominator", "Conqueror", "Vanquisher", "Warlord", "Marshal" };
		size_t space = aName.find(' ');
		if (space == std::string::npos || aName.find(' ', space + 1) != std::string::npos) { return true; }
		std::string first = aName.substr(0, space), second = aName.substr(space + 1);
		bool tier = false, rank = false;
		for (const char* text : kTiers) { tier = tier || first == text; }
		for (const char* text : kRanks) { rank = rank || second == text; }
		return !(tier && rank);
	}

	std::string DisplayAccount(const std::string& aAccount)
	{
		std::string name = !aAccount.empty() && aAccount[0] == ':' ? aAccount.substr(1) : aAccount;
		size_t dot = name.rfind('.');
		bool numbered = dot != std::string::npos && dot + 1 < name.size() &&
			std::all_of(name.begin() + dot + 1, name.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
		return numbered ? name.substr(0, dot) : name;
	}

	RosterMember& Session::GetMember(const std::string& aAccount)
	{
		RosterMember& member = m_Roster[aAccount];
		if (member.Account.empty()) { member.Account = aAccount; }
		return member;
	}

	const RosterMember* Session::FindMember(const std::string& aAccount) const
	{
		auto it = m_Roster.find(aAccount);
		return it == m_Roster.end() ? nullptr : &it->second;
	}

	bool Session::InOrder(const std::string& aAccount) const
	{
		const std::vector<std::string>& order = m_Tracker.Order();
		return std::find(order.begin(), order.end(), aAccount) != order.end();
	}

	std::string Session::Named(const std::string& aAccount) const
	{
		const std::vector<std::string>& order = m_Tracker.Order();
		auto it = std::find(order.begin(), order.end(), aAccount);
		std::string name = DisplayAccount(aAccount);
		if (it == order.end()) { return name; }
		return std::to_string(it - order.begin() + 1) + ". " + name;
	}

	int Session::SelfPlace() const
	{
		if (m_SelfAccount.empty()) { return 0; }
		const std::vector<std::string>& order = m_Tracker.Order();
		auto it = std::find(order.begin(), order.end(), m_SelfAccount);
		return it == order.end() ? 0 : static_cast<int>(it - order.begin()) + 1;
	}

	std::string Session::PlaceChange(int aPlaceBefore) const
	{
		int now = SelfPlace();
		if (now == aPlaceBefore) { return {}; }
		if (now == 0) { return " - you are not in it any more"; }
		if (aPlaceBefore == 0) { return " - you are now " + std::to_string(now) + "."; }
		return " - you are now " + std::to_string(now) + ". (was " + std::to_string(aPlaceBefore) + ".)";
	}

	int Session::SelfStanding(uint64_t aNowMs) const
	{
		if (m_SelfAccount.empty()) { return 0; }
		TurnView turn = m_Tracker.GetTurn(aNowMs);
		if (turn.UpIndex >= 0 && turn.Rows[turn.UpIndex].Account == m_SelfAccount) { return 1; }
		if (turn.BackupIndex >= 0 && turn.Rows[turn.BackupIndex].Account == m_SelfAccount) { return 2; }
		return 0;
	}

	std::string Session::StandingChange(int aBefore, int aAfter) const
	{
		if (aAfter == aBefore || aAfter == 0) { return {}; }
		return aAfter == 1 ? " - you are up now" : " - you are the backup now";
	}

	void Session::Notify(NoticeKind aKind, const std::string& aAccount, std::string aText)
	{
		m_Notices.push_back(Notice{ aKind, aAccount, std::move(aText) });
	}

	void Session::SetAgent(uint64_t aId, const std::string& aAccount, uint16_t aInstId)
	{
		if (aId == 0) { return; }
		AgentRef& ref = m_Agents[aId];
		uint16_t oldInst = ref.InstanceId;
		uint16_t newInst = IsValidInstanceId(aInstId) ? aInstId : oldInst;
		if (IsValidInstanceId(oldInst) && oldInst != newInst)
		{
			auto instIt = m_InstanceToAgent.find(oldInst);
			if (instIt != m_InstanceToAgent.end() && instIt->second == aId) { m_InstanceToAgent.erase(instIt); }
		}
		ref.Account = aAccount;
		ref.InstanceId = newInst;
		if (IsValidInstanceId(newInst)) { m_InstanceToAgent[newInst] = aId; }
	}

	void Session::EraseAgent(uint64_t aId)
	{
		auto it = m_Agents.find(aId);
		if (it == m_Agents.end()) { return; }
		uint16_t oldInst = it->second.InstanceId;
		m_Agents.erase(it);
		if (!IsValidInstanceId(oldInst)) { return; }
		auto instIt = m_InstanceToAgent.find(oldInst);
		if (instIt != m_InstanceToAgent.end() && instIt->second == aId)
		{
			m_InstanceToAgent.erase(instIt);
			for (const auto& [otherId, otherRef] : m_Agents)
			{
				if (otherRef.InstanceId == oldInst) { m_InstanceToAgent[oldInst] = otherId; break; }
			}
		}
	}

	std::string Session::AccountByInstance(uint16_t aInstanceId) const
	{
		if (!IsValidInstanceId(aInstanceId)) { return {}; }
		auto instIt = m_InstanceToAgent.find(aInstanceId);
		if (instIt == m_InstanceToAgent.end()) { return {}; }
		auto agentIt = m_Agents.find(instIt->second);
		return agentIt == m_Agents.end() ? std::string{} : agentIt->second.Account;
	}

	std::string Session::ResolveAccount(uint64_t aId, uint16_t aInstanceId)
	{
		if (aId == 0) { return {}; }
		auto it = m_Agents.find(aId);
		if (it != m_Agents.end())
		{
			if (IsValidInstanceId(aInstanceId) && it->second.InstanceId != aInstanceId)
			{
				uint16_t oldInst = it->second.InstanceId;
				if (IsValidInstanceId(oldInst))
				{
					auto instIt = m_InstanceToAgent.find(oldInst);
					if (instIt != m_InstanceToAgent.end() && instIt->second == aId) { m_InstanceToAgent.erase(instIt); }
				}
				it->second.InstanceId = aInstanceId;
				m_InstanceToAgent[aInstanceId] = aId;
			}
			return it->second.Account;
		}

		auto alias = m_Aliases.find(aId);
		if (alias != m_Aliases.end())
		{
			auto aliased = m_Agents.find(alias->second);
			if (aliased != m_Agents.end()) { return aliased->second.Account; }
		}

		if (!IsValidInstanceId(aInstanceId)) { return {}; }
		auto instIt = m_InstanceToAgent.find(aInstanceId);
		if (instIt != m_InstanceToAgent.end())
		{
			auto agentIt = m_Agents.find(instIt->second);
			if (agentIt != m_Agents.end())
			{
				if (m_Aliases.size() < kMaxAliases) { m_Aliases[aId] = instIt->second; }
				return agentIt->second.Account;
			}
		}
		return {};
	}

	std::string Session::ResolveAccountWithFallback(const ArcDps::Agent* aAgent, uint64_t aId, uint16_t aInstId, bool aAllowNameScan, uint16_t aMasterInstId)
	{
		if (aAgent != nullptr && aAgent->IsSelf != 0 && !m_SelfAccount.empty())
		{
			return m_SelfAccount;
		}
		std::string resolved = ResolveAccount(aId, aInstId);
		if (!resolved.empty() || !aAllowNameScan || aMasterInstId != 0) { return resolved; }

		// Only scan squad character names for non-minion player agents (professions 1-9) on revive-relevant events.
		if (aAgent != nullptr && aAgent->Profession >= 1 && aAgent->Profession <= 9 &&
			aAgent->Name != nullptr && aAgent->Name[0] != '\0')
		{
			std::string charName = aAgent->Name;
			if (IsUsableCharacterName(charName))
			{
				std::string match;
				for (const auto& [acc, member] : m_Roster)
				{
					if (member.Character == charName)
					{
						if (!match.empty()) { match.clear(); break; }
						match = acc;
					}
				}
				if (!match.empty())
				{
					SetAgent(aId, match, aInstId);
					return match;
				}
			}
		}
		return {};
	}

	ReviveGroup Session::CachedReviveGroupByName(uint32_t aSkillId, const char* aSkillName)
	{
		if (aSkillId != 0)
		{
			auto it = m_SkillNameCache.find(aSkillId);
			if (it != m_SkillNameCache.end()) { return it->second; }
		}
		if (aSkillName == nullptr || aSkillName[0] == '\0') { return ReviveGroup::Count; }
		ReviveGroup group = FindReviveGroupByName(aSkillName);
		if (aSkillId != 0 && m_SkillNameCache.size() < 4096)
		{
			m_SkillNameCache[aSkillId] = group;
		}
		return group;
	}

	void Session::UpdateSelfAgent(const ArcDps::Agent* aAgent, uint16_t aInstId)
	{
		if (aAgent == nullptr || aAgent->IsSelf == 0 || aAgent->Id == 0 || m_SelfAccount.empty()) { return; }
		SetAgent(aAgent->Id, m_SelfAccount, aInstId);
	}

	uint64_t Session::NormalizeEventTime(uint64_t aEventTime, uint64_t aNowMs)
	{
		if (aEventTime == 0 || aNowMs == 0) { return aNowMs ? aNowMs : aEventTime; }
		// Demo / FakeSquad events already use the same clock as aNowMs.
		if (!m_HasClockOffset && aEventTime <= aNowMs && aNowMs - aEventTime <= 10000)
		{
			return aEventTime;
		}
		// ArcDPS timestamps events as (timeGetTime() - arc_startup_timeGetTime).
		// Strictly refine m_ClockOffsetMs to the minimum observed offset so loading hitches or lag spikes never skew it upward.
		if (aNowMs > aEventTime + kSquadFeedDelayMs)
		{
			uint64_t candidate = aNowMs - aEventTime - kSquadFeedDelayMs;
			if (!m_HasClockOffset || candidate < m_ClockOffsetMs)
			{
				m_ClockOffsetMs = candidate;
				m_HasClockOffset = true;
			}
		}
		uint64_t mapped = aEventTime + m_ClockOffsetMs;
		return mapped > aNowMs ? aNowMs : mapped;
	}

	void Session::RecordBackupSkillUse(uint64_t aTimeMs, const std::string& aAccount, ReviveGroup aGroup)
	{
		if (aAccount.empty() || aGroup == ReviveGroup::Count) { return; }
		if (m_Tracker.IsRecentlyUsed(aTimeMs, aAccount, aGroup)) { return; }

		bool inTurn = m_Tracker.IsCastInTurn(aTimeMs, aAccount, aGroup);
		if (!m_Tracker.MarkUsed(aTimeMs, aAccount, aGroup)) { return; }
		GetMember(aAccount).SeenGroups |= GroupBit(aGroup);
		m_Stats.OnCast(aTimeMs, aAccount, true, CastEnd::Full, inTurn);
		TakeAttributions();
	}

	void Session::MarkPlayerUsed(const std::string& aAccount, uint64_t aNowMs)
	{
		std::string target = aAccount.empty() ? m_SelfAccount : aAccount;
		if (target.empty()) { return; }
		ReviveGroup group = ReviveGroup::Count;
		if (const RosterMember* member = FindMember(target))
		{
			group = DefaultGroupForProfession(member->Profession);
		}
		if (group == ReviveGroup::Count)
		{
			if (const PlayerStatus* status = m_Tracker.FindPlayer(target))
			{
				if (!status->Skills.empty()) { group = status->Skills.back().Group; }
			}
		}
		RecordBackupSkillUse(aNowMs, target, group);
	}

	void Session::MarkPlayerReady(const std::string& aAccount, uint64_t aNowMs)
	{
		std::string target = aAccount.empty() ? m_SelfAccount : aAccount;
		if (target.empty()) { return; }
		std::vector<ReviveGroup> groups;
		if (const PlayerStatus* status = m_Tracker.FindPlayer(target))
		{
			groups.reserve(status->Skills.size() + 1);
			for (const SkillStatus& skill : status->Skills) { groups.push_back(skill.Group); }
		}
		if (const RosterMember* member = FindMember(target))
		{
			ReviveGroup def = DefaultGroupForProfession(member->Profession);
			if (def != ReviveGroup::Count && std::find(groups.begin(), groups.end(), def) == groups.end())
			{
				groups.push_back(def);
			}
		}
		for (ReviveGroup group : groups)
		{
			m_Tracker.MarkSkillReady(aNowMs, target, group, true);
		}
	}

	void Session::OnCombat(const ArcDps::EvCombatData& aData, uint64_t aNowMs, bool aIsLocal)
	{
		if (aIsLocal || aData.Ev == nullptr) { return; }
		const ArcDps::CombatEvent& ev = *aData.Ev;
		uint8_t sc = ev.IsStatechange;
		uint64_t srcId = aData.Src ? aData.Src->Id : ev.SrcAgent;
		uint64_t dstId = aData.Dst ? aData.Dst->Id : ev.DstAgent;

		UpdateSelfAgent(aData.Src, ev.SrcInstId);
		UpdateSelfAgent(aData.Dst, ev.DstInstId);
		uint64_t evTime = NormalizeEventTime(ev.Time, aNowMs);

		switch (sc)
		{
		case ArcDps::CBTS_SQCOMBATSTART: m_CombatSinceMs = aNowMs; m_OutOfCombatSinceMs = 0; return;
		case ArcDps::CBTS_SQCOMBATEND:
		{
			m_CombatSinceMs = 0;
			m_OutOfCombatSinceMs = aNowMs;
			for (auto& [acc, member] : m_Roster) { member.InCombat = false; }
			m_PendingSignets.clear();
			return;
		}
		case ArcDps::CBTS_ENTERCOMBAT:
		{
			if (m_CombatSinceMs == 0) { m_CombatSinceMs = aNowMs; m_OutOfCombatSinceMs = 0; }
			std::string account = ResolveAccountWithFallback(aData.Src, srcId, ev.SrcInstId, false, ev.SrcMasterInstId);
			if (!account.empty())
			{
				RosterMember& member = GetMember(account);
				member.LastEventMs = aNowMs;
				member.InCombat = true;
			}
			return;
		}
		case ArcDps::CBTS_EXITCOMBAT:
		{
			std::string account = ResolveAccountWithFallback(aData.Src, srcId, ev.SrcInstId, false, ev.SrcMasterInstId);
			if (!account.empty())
			{
				RosterMember& member = GetMember(account);
				member.LastEventMs = aNowMs;
				member.InCombat = false;
				std::erase_if(m_PendingSignets, [&](const PendingSignet& aPending) { return aPending.Account == account; });
			}
			return;
		}
		case ArcDps::CBTS_ANIMATIONSTART:
		{
			m_AnimationEventsSeen = true;
			const ReviveSkill* skill = FindReviveSkill(ev.SkillId);
			std::string account = ResolveAccountWithFallback(aData.Src, srcId, ev.SrcInstId, skill != nullptr, ev.SrcMasterInstId);
			if (account.empty()) { return; }
			GetMember(account).LastEventMs = aNowMs;
			m_Tracker.OnActivity(evTime, account);
			if (skill && skill->IsPlayerCast)
			{
				m_Tracker.OnCastStart(evTime, account, ev.SkillId);
				GetMember(account).SeenGroups |= GroupBit(skill->Group);
			}
			return;
		}
		case ArcDps::CBTS_ANIMATIONSTOP:
		{
			m_AnimationEventsSeen = true;
			const ReviveSkill* skill = FindReviveSkill(ev.SkillId);
			if (skill == nullptr) { return; }
			if (!skill->IsPlayerCast)
			{
				std::string owner = AccountByInstance(ev.SrcMasterInstId);
				if (!owner.empty())
				{
					RecordBackupSkillUse(evTime, owner, skill->Group);
					m_Tracker.OnOwnedEffect(evTime, owner, ev.SkillId);
				}
				TakeAttributions();
				return;
			}
			std::string account = ResolveAccountWithFallback(aData.Src, srcId, ev.SrcInstId, true, ev.SrcMasterInstId);
			if (account.empty()) { return; }

			// If a secondary backup trigger already counted this cast a moment ago, skip double-counting.
			if (m_Tracker.IsRecentlyUsed(evTime, account, skill->Group))
			{
				if (!m_IllusionApplySeen && skill->Group == ReviveGroup::IllusionOfLife)
				{
					MatchIllusion(evTime, account, true);
				}
				return;
			}

			bool used = CountsAsUsed(*skill, ev.Result, ev.BuffDmg, ev.Value, ev.IsActivation);
			bool inTurn = used && m_Tracker.IsCastInTurn(evTime, account, skill->Group);
			const PlayerStatus* caster = m_Tracker.FindPlayer(account);
			CastEnd ending = CastEnd::Full;
			if (!used)
			{
				switch (ev.Result)
				{
				case ArcDps::ANIMSTOP_COMMAND:   ending = CastEnd::ByHand; break;
				case ArcDps::ANIMSTOP_INTERRUPT: ending = CastEnd::Interrupted; break;
				case ArcDps::ANIMSTOP_MOVEDODGE: ending = CastEnd::Movement; break;
				default: ending = CastEnd::ByHand; break;
				}
				if (caster && caster->Life != LifeState::Alive) { ending = CastEnd::WentDown; }
			}
			m_Stats.OnCast(evTime, account, used, ending, inTurn);

			m_Tracker.OnCastStop(evTime, account, ev.SkillId, ev.Result, ev.BuffDmg, ev.Value, ev.IsActivation);
			TakeAttributions();
			if (!m_IllusionApplySeen && skill->Group == ReviveGroup::IllusionOfLife && used)
			{
				MatchIllusion(evTime, account, true);
			}
			return;
		}
		case ArcDps::CBTS_CHANGEDOWN:
		case ArcDps::CBTS_CHANGEUP:
		case ArcDps::CBTS_CHANGEDEAD:
		{
			std::string account = ResolveAccountWithFallback(aData.Src, srcId, ev.SrcInstId, true, ev.SrcMasterInstId);
			if (account.empty()) { return; }
			RosterMember& member = GetMember(account);
			member.LastEventMs = aNowMs;
			LifeState state = sc == ArcDps::CBTS_CHANGEDOWN ? LifeState::Downed
				: sc == ArcDps::CBTS_CHANGEDEAD ? LifeState::Dead : LifeState::Alive;
			if (state != LifeState::Alive)
			{
				if (state == LifeState::Dead) { member.InCombat = false; }
				std::erase_if(m_PendingSignets, [&](const PendingSignet& aPending) { return aPending.Account == account; });
			}
			m_Tracker.OnLifeState(evTime, account, state);
			TakeAttributions();
			if (state == LifeState::Downed) { m_Stats.OnDown(evTime, account, ChanceNow(evTime)); }
			else if (state == LifeState::Dead) { m_Stats.OnDead(evTime, account); }
			else { m_PendingUps.push_back(PendingUp{ account, evTime, aNowMs }); }
			if (state != LifeState::Alive) { m_Illusions.erase(account); }
			if (sc == ArcDps::CBTS_CHANGEUP && !m_IllusionApplySeen) { MatchIllusion(evTime, account, false); }
			return;
		}
		case ArcDps::CBTS_COMBAT:
		case ArcDps::CBTS_BUFFAPPLY:
		case ArcDps::CBTS_BUFFINITIAL:
		{
			std::string srcAccount = ResolveAccountWithFallback(aData.Src, srcId, ev.SrcInstId, false, ev.SrcMasterInstId);
			std::string dstAccount = ResolveAccountWithFallback(aData.Dst, dstId, ev.DstInstId, false, ev.DstMasterInstId);
			if (!srcAccount.empty())
			{
				GetMember(srcAccount).LastEventMs = aNowMs;
				m_Tracker.OnActivity(evTime, srcAccount);
			}
			if (!dstAccount.empty()) { GetMember(dstAccount).LastEventMs = aNowMs; }

			auto matchesProfession = [this](const std::string& aAccount, ReviveGroup aGroup) -> bool
			{
				const RosterMember* member = FindMember(aAccount);
				return member != nullptr && DefaultGroupForProfession(member->Profession) == aGroup;
			};

			// Signet passive presence (9162 / 10610) MUST be handled first so name matching never treats
			// a passive signet buff as an active cast.
			if (ev.SkillId == kSignetOfMercyPassive || ev.SkillId == kSignetOfUndeathPassive)
			{
				if (sc == ArcDps::CBTS_COMBAT && ev.IsBuffRemove != 0) { return; }
				if (dstAccount.empty()) { dstAccount = ResolveAccountWithFallback(aData.Dst, dstId, ev.DstInstId, true, ev.DstMasterInstId); }
				if (!dstAccount.empty())
				{
					ReviveGroup group = ev.SkillId == kSignetOfMercyPassive ? ReviveGroup::SignetOfMercy : ReviveGroup::SignetOfUndeath;
					GetMember(dstAccount).SeenGroups |= GroupBit(group);
					std::erase_if(m_PendingSignets, [&](const PendingSignet& aPending) { return aPending.Account == dstAccount && aPending.Group == group; });
					m_Tracker.MarkSkillReady(evTime, dstAccount, group, false);
				}
				return;
			}

			// Ignore initial pre-existing buffs and buff-removal combat ticks for all cast-detection backups below.
			if (sc == ArcDps::CBTS_BUFFINITIAL || (sc == ArcDps::CBTS_COMBAT && ev.IsBuffRemove != 0)) { return; }

			// Backup 0: Illusion of Life effect (10346) on revived ally (must run before name matching).
			if (ev.SkillId == kIllusionOfLifeEffect)
			{
				bool isApply = sc == ArcDps::CBTS_BUFFAPPLY || (sc == ArcDps::CBTS_COMBAT && ev.Buff != 0 && ev.Value > 0);
				if (!isApply || ev.Iff == IFF_FOE) { return; }
				if (srcAccount.empty()) { srcAccount = ResolveAccountWithFallback(aData.Src, srcId, ev.SrcInstId, true, ev.SrcMasterInstId); }
				if (dstAccount.empty()) { dstAccount = ResolveAccountWithFallback(aData.Dst, dstId, ev.DstInstId, true, ev.DstMasterInstId); }

				// A downed player can NEVER cast Illusion of Life on themselves (even if they are a Mesmer/Troubadour).
				// Unattributed ground-AoE 10346 events often arrive with src == dst.
				std::string caster = srcAccount;
				if ((caster.empty() || caster == dstAccount) && ev.SrcMasterInstId != 0)
				{
					caster = AccountByInstance(ev.SrcMasterInstId);
				}
				if (caster.empty() || caster == dstAccount || !matchesProfession(caster, ReviveGroup::IllusionOfLife))
				{
					// Only infer caster if there is uniquely one squad Mesmer actively casting Illusion of Life.
					caster.clear();
					std::string uniqueCastingMesmer;
					bool ambiguous = false;
					for (const auto& [acc, member] : m_Roster)
					{
						if (member.Profession != 7 || !member.OnMap || acc == dstAccount) { continue; }
						const PlayerStatus* st = m_Tracker.FindPlayer(acc);
						if (st == nullptr) { continue; }
						for (const SkillStatus& sk : st->Skills)
						{
							bool activeCast = sk.State == SkillState::Casting ||
								(st->Life != LifeState::Alive && sk.CastStartMs != 0 && evTime >= sk.CastStartMs &&
									evTime - sk.CastStartMs <= 2500 && sk.LastUsedMs < sk.CastStartMs);
							if (sk.Group == ReviveGroup::IllusionOfLife && activeCast)
							{
								if (!uniqueCastingMesmer.empty()) { ambiguous = true; break; }
								uniqueCastingMesmer = acc;
							}
						}
						if (ambiguous) { break; }
					}
					if (!ambiguous && !uniqueCastingMesmer.empty()) { caster = uniqueCastingMesmer; }
				}

				if (!dstAccount.empty())
				{
					m_IllusionApplySeen = true;
					uint64_t length = ev.Value > 0 ? static_cast<uint64_t>(ev.Value) : 15000;
					m_Illusions[dstAccount] = IllusionState{ evTime + length, caster };
				}
				if (!caster.empty() && caster != dstAccount && matchesProfession(caster, ReviveGroup::IllusionOfLife))
				{
					RecordBackupSkillUse(evTime, caster, ReviveGroup::IllusionOfLife);
				}
				return;
			}

			// Backup 1: Direct revive skill / effect ID (69381 Spirit of Nature summon, 5764 Renewal of Fire, 5765 Renewal of Air, etc.)
			if (const ReviveSkill* skill = FindReviveSkill(ev.SkillId))
			{
				if (sc == ArcDps::CBTS_BUFFAPPLY && ev.Iff == IFF_FOE) { return; }
				if (srcAccount.empty()) { srcAccount = ResolveAccountWithFallback(aData.Src, srcId, ev.SrcInstId, true, ev.SrcMasterInstId); }
				if (dstAccount.empty()) { dstAccount = ResolveAccountWithFallback(aData.Dst, dstId, ev.DstInstId, true, ev.DstMasterInstId); }
				if (skill->IsPlayerCast)
				{
					std::string caster = srcAccount;
					if (caster.empty() && ev.SrcMasterInstId != 0) { caster = AccountByInstance(ev.SrcMasterInstId); }
					// Only 69381 (Spirit of Nature self-summon buff) may use dstAccount when src is missing;
					// never blame dstAccount for targeted/enemy skills (e.g. an enemy Battle Standard hitting our Warrior).
					if (caster.empty() && ev.SkillId == 69381 && sc == ArcDps::CBTS_BUFFAPPLY && !dstAccount.empty())
					{
						const PlayerStatus* dstStatus = m_Tracker.FindPlayer(dstAccount);
						if (dstStatus == nullptr || dstStatus->Life == LifeState::Alive) { caster = dstAccount; }
					}
					if (!caster.empty() && matchesProfession(caster, skill->Group))
					{
						RecordBackupSkillUse(evTime, caster, skill->Group);
					}
				}
				else
				{
					std::string owner = AccountByInstance(ev.SrcMasterInstId);
					if (owner.empty()) { owner = srcAccount; }
					if (!owner.empty() && matchesProfession(owner, skill->Group))
					{
						RecordBackupSkillUse(evTime, owner, skill->Group);
						m_Tracker.OnOwnedEffect(evTime, owner, ev.SkillId);
						TakeAttributions();
					}
				}
				return;
			}

			// Backup 2: Spirit of Nature Renewal species ID (6649)
			if (aData.Src && aData.Src->Profession == kSpiritOfNatureSpecies)
			{
				std::string owner = AccountByInstance(ev.SrcMasterInstId);
				if (!owner.empty() && matchesProfession(owner, ReviveGroup::SpiritOfNature))
				{
					RecordBackupSkillUse(evTime, owner, ReviveGroup::SpiritOfNature);
					return;
				}
			}

			// Backup 3: Cached skill name or summoned NPC/minion name ("Spirit of Nature Renewal", "Battle Standard", etc.)
			{
				ReviveGroup byName = CachedReviveGroupByName(ev.SkillId, aData.SkillName);
				bool fromSummon = false;
				if (byName == ReviveGroup::Count && aData.Src && (aData.Src->Profession == 0 || aData.Src->Profession > 9) && aData.Src->Name)
				{
					byName = FindSummonReviveGroupByName(aData.Src->Name);
					fromSummon = byName != ReviveGroup::Count;
				}
				if (byName != ReviveGroup::Count)
				{
					if (srcAccount.empty() && !fromSummon) { srcAccount = ResolveAccountWithFallback(aData.Src, srcId, ev.SrcInstId, true, ev.SrcMasterInstId); }
					if (dstAccount.empty()) { dstAccount = ResolveAccountWithFallback(aData.Dst, dstId, ev.DstInstId, true, ev.DstMasterInstId); }
					std::string caster = fromSummon ? AccountByInstance(ev.SrcMasterInstId) : srcAccount;
					if (caster.empty() && ev.SrcMasterInstId != 0) { caster = AccountByInstance(ev.SrcMasterInstId); }
					// Never fall back to dstAccount or DstMasterInstId (enemy/ally casts hitting a squadmate),
					// and ignore self-targeted ticks for ally-only revives (blocks passive signet life-force ticks).
					bool allyOnlyRevive = byName == ReviveGroup::SignetOfMercy ||
						byName == ReviveGroup::SignetOfUndeath ||
						byName == ReviveGroup::IllusionOfLife;
					if (!caster.empty() && matchesProfession(caster, byName) &&
						(!allyOnlyRevive || (!dstAccount.empty() && caster != dstAccount)))
					{
						RecordBackupSkillUse(evTime, caster, byName);
					}
					return;
				}
			}

			// Backup 4: Battle Standard simultaneous Might + Fury + Swiftness boon pulse from a summoned banner entity
			// (never from a player agent directly, which would false-trigger on Shouts/Warhorn/Paragon/Relic of the Pack).
			if (ev.SkillId == kBoonFury || ev.SkillId == kBoonSwiftness || ev.SkillId == kBoonMight)
			{
				bool isBoonApply = sc == ArcDps::CBTS_BUFFAPPLY ||
					(sc == ArcDps::CBTS_COMBAT && ev.Buff != 0 && ev.Value != 0);
				bool isNonPlayerSource = srcAccount.empty() && ev.SrcMasterInstId != 0 &&
					(aData.Src == nullptr || aData.Src->Profession == 0 || aData.Src->Profession > 9);
				if (isBoonApply && isNonPlayerSource && ev.Iff != IFF_FOE)
				{
					bool bannerFury = ev.SkillId == kBoonFury && ev.Value >= 5500 && ev.Value <= 12500;
					bool bannerSwift = ev.SkillId == kBoonSwiftness && ev.Value >= 11500 && ev.Value <= 24500;
					bool bannerMight = ev.SkillId == kBoonMight && ev.Value >= 11500 && ev.Value <= 24500;
					if (bannerFury || bannerSwift || bannerMight)
					{
						std::string owner = AccountByInstance(ev.SrcMasterInstId);
						if (!owner.empty() && matchesProfession(owner, ReviveGroup::BattleStandard))
						{
							MinionBoonState& state = m_MinionBoons[srcId];
							if (state.FirstMs == 0 || evTime > state.FirstMs + 50) { state = MinionBoonState{ evTime, 0 }; }
							if (bannerMight) { state.Mask |= 1; }
							if (bannerFury) { state.Mask |= 2; }
							if (bannerSwift) { state.Mask |= 4; }
							if ((state.Mask & 7) == 7)
							{
								state.Mask = 0;
								RecordBackupSkillUse(evTime, owner, ReviveGroup::BattleStandard);
								return;
							}
						}
					}
				}
			}
			return;
		}
		case ArcDps::CBTS_BUFFREMOVE_ALL:
		case ArcDps::CBTS_BUFFREMOVE_SINGLE:
		{
			std::string srcAccount = ResolveAccountWithFallback(aData.Src, srcId, ev.SrcInstId, true, ev.SrcMasterInstId);
			if (ev.SkillId == kIllusionOfLifeEffect)
			{
				if (!srcAccount.empty()) { m_Illusions.erase(srcAccount); }
				return;
			}
			// Backup 7: Signet passive removal (9162 / 10610).
			// Passive signets are also stripped when mounting Warclaw, using siege, swimming, swapping skills, or going down.
			// When animation events are active (patched ArcDPS), only confirm an active signet cast; otherwise defer 500 ms
			// while personally in combat so same-tick downs/exits cancel cleanly.
			if (sc == ArcDps::CBTS_BUFFREMOVE_ALL &&
				(ev.SkillId == kSignetOfMercyPassive || ev.SkillId == kSignetOfUndeathPassive) &&
				ev.IsBuffRemove != CBTB_MANUAL && !srcAccount.empty())
			{
				ReviveGroup group = ev.SkillId == kSignetOfMercyPassive ? ReviveGroup::SignetOfMercy : ReviveGroup::SignetOfUndeath;
				const RosterMember* member = FindMember(srcAccount);
				const PlayerStatus* status = m_Tracker.FindPlayer(srcAccount);
				if (member != nullptr && member->OnMap && DefaultGroupForProfession(member->Profession) == group &&
					(status == nullptr || (status->Life == LifeState::Alive && !status->Away)))
				{
					bool castingThis = false;
					if (status != nullptr)
					{
						for (const SkillStatus& sk : status->Skills)
						{
							if (sk.Group == group && sk.State == SkillState::Casting) { castingThis = true; break; }
						}
					}
					if (castingThis)
					{
						RecordBackupSkillUse(evTime, srcAccount, group);
					}
					else if (!m_AnimationEventsSeen && member->InCombat)
					{
						std::erase_if(m_PendingSignets, [&](const PendingSignet& aPending) { return aPending.Account == srcAccount && aPending.Group == group; });
						m_PendingSignets.push_back(PendingSignet{ srcAccount, group, evTime, aNowMs });
					}
				}
			}
			return;
		}
		default:
			return;
		}
	}

	void Session::OnAgentUpdate(const ArcDps::EvAgentUpdate& aUpdate, uint64_t aNowMs)
	{
		std::string account = aUpdate.Account;
		if (account.empty()) { return; }
		bool isSelf = aUpdate.Self != 0;
		bool added = aUpdate.Added != 0;
		m_Aliases.clear();

		RosterMember& member = GetMember(account);
		if (isSelf)
		{
			m_SelfAccount = account;
			if (!member.IsSelf && member.Role == SquadRole::None) { OnSelfLeftSquad(); }
			member.IsSelf = true;
			if (added) { m_ResyncAtMs = aNowMs + kResyncAfterMs; }
			if (added) { m_IllusionApplySeen = false; }
			if (!added)
			{
				m_LastSelfLeaveMs = aNowMs;
				m_ResyncAtMs = 0;
				std::erase_if(m_PendingLeaves, [&](const PendingLeave& aLeave) { return aLeave.TimeMs + kSelfLeaveSlackMs >= aNowMs; });
			}
		}

		if (!added)
		{
			EraseAgent(aUpdate.Id);
			member.OnMap = false;
			member.InCombat = false;
			std::erase_if(m_PendingSignets, [&](const PendingSignet& aPending) { return aPending.Account == account; });
			int standing = SelfStanding(aNowMs);
			m_Tracker.SetAway(aNowMs, account, true);
			if (!isSelf && member.InSquad && InOrder(account))
			{
				m_PendingLeaves.push_back(PendingLeave{ account, aNowMs, member.Profession, standing });
			}
			return;
		}

		SetAgent(aUpdate.Id, account, static_cast<uint16_t>(aUpdate.InstanceId));
		if (!member.OnMap) { m_Tracker.MarkSeenSince(aNowMs, account); }
		member.LastEventMs = aNowMs;
		uint32_t previousProfession = member.Profession;
		std::string previousCharacter = member.Character;
		member.Character = aUpdate.Character;
		if (aUpdate.Profession != 0)
		{
			member.Profession = aUpdate.Profession;
			member.Elite = aUpdate.Elite;
		}
		if (!m_Subgroups.count(account)) { member.Subgroup = aUpdate.Subgroup; }
		member.OnMap = true;
		m_Tracker.SetAway(aNowMs, account, false);
		std::erase_if(m_PendingLeaves, [&](const PendingLeave& aLeave) { return aLeave.Account == account; });

		bool swappedProfession = previousProfession != 0 && aUpdate.Profession != 0 && previousProfession != aUpdate.Profession;
		bool swappedCharacter = !swappedProfession && previousCharacter != member.Character &&
			IsUsableCharacterName(previousCharacter) && IsUsableCharacterName(member.Character);
		bool changed = swappedProfession || swappedCharacter;
		if (changed) { m_Tracker.ForgetSkills(account); member.SeenGroups = 0; }
		if (m_Substitutes && !m_Vacancies.empty())
		{
			if (!isSelf && !InOrder(account) && SureReviver(member)) { ReclaimPlace(account, aNowMs, SubgroupOf(account)); }
			MatchSubstitutes(aNowMs);
		}
		if (isSelf || !InOrder(account)) { m_Reported.erase(account); return; }

		if (changed)
		{
			int standing = SelfStanding(aNowMs);
			std::string text = Named(account) + (swappedProfession
				? " swapped to " + std::string(ProfessionShortName(member.Profession))
				: " swapped character");
			if (m_Substitutes && SureReviver(member))
			{
				text += ", keeps their place";
			}
			else
			{
				if (!IsReviveProfession(member.Profession)) { text += " (no revive skill)"; }
				DropFromOrder(account, SubgroupOf(account), aNowMs);
				text += ", out of the order";
			}
			Notify(NoticeKind::ChangedProfession, account, text + StandingChange(standing, SelfStanding(aNowMs)));
			MatchSubstitutes(aNowMs);
		}
		else if (m_Reported.count(account))
		{
			Notify(NoticeKind::Returned, account, Named(account) + " is back (" + ProfessionShortName(member.Profession) + ")");
		}
		m_Reported.erase(account);
	}

	void Session::OnRole(const std::string& aAccount, SquadRole aRole, uint16_t aSubgroup, uint64_t aNowMs)
	{
		if (aAccount.empty() || aRole == SquadRole::Unknown) { return; }
		m_HasRoles = true;
		RosterMember& member = GetMember(aAccount);
		member.Role = aRole;
		if (aSubgroup != 0) { member.Subgroup = aSubgroup; }

		if (member.IsSelf && aRole == SquadRole::None) { OnSelfLeftSquad(); }

		bool inSquad = aRole == SquadRole::Leader || aRole == SquadRole::Lieutenant || aRole == SquadRole::Member;
		uint16_t previousGroup = SubgroupOf(aAccount);
		if (inSquad && aSubgroup != 0 && aSubgroup != previousGroup)
		{
			bool toBench = previousGroup != 0 && IsBench(aSubgroup, aAccount);
			m_Subgroups[aAccount] = aSubgroup;
			std::erase_if(m_Arrivals, [&](const Arrival& aArrival) { return aArrival.Account == aAccount; });
			if (m_Substitutes)
			{
				if (previousGroup == 0)
				{
					ReclaimPlace(aAccount, aNowMs, 0);
				}
				else if (InOrder(aAccount))
				{
					if (toBench)
					{
						m_LastBenched = aSubgroup;
						int standing = SelfStanding(aNowMs);
						std::string name = Named(aAccount);
						DropFromOrder(aAccount, previousGroup, aNowMs);
						Notify(NoticeKind::Substituted, aAccount, name + " went to the bench, out of the order" +
							StandingChange(standing, SelfStanding(aNowMs)));
					}
				}
				else if (!ReclaimPlace(aAccount, aNowMs, aSubgroup))
				{
					m_Arrivals.push_back(Arrival{ aAccount, aSubgroup, aNowMs, IsBench(previousGroup, aAccount) });
				}
				MatchSubstitutes(aNowMs);
			}
		}

		if (inSquad == member.InSquad) { return; }
		member.InSquad = inSquad;
		if (inSquad || member.IsSelf || aRole != SquadRole::None) { return; }

		int standing = SelfStanding(aNowMs);
		m_Tracker.SetAway(aNowMs, aAccount, true);
		std::erase_if(m_PendingLeaves, [&](const PendingLeave& aLeave) { return aLeave.Account == aAccount; });
		std::erase_if(m_Arrivals, [&](const Arrival& aArrival) { return aArrival.Account == aAccount; });
		m_Subgroups.erase(aAccount);
		if (InOrder(aAccount))
		{
			std::string name = Named(aAccount);
			bool report = !m_Reported.count(aAccount);
			DropFromOrder(aAccount, previousGroup, aNowMs);
			if (report)
			{
				Notify(NoticeKind::LeftSquad, aAccount, name + " left the squad, out of the order" +
					StandingChange(standing, SelfStanding(aNowMs)));
				m_Reported[aAccount] = true;
			}
			MatchSubstitutes(aNowMs);
		}
	}

	uint16_t Session::SubgroupOf(const std::string& aAccount) const
	{
		auto it = m_Subgroups.find(aAccount);
		return it == m_Subgroups.end() ? 0 : it->second;
	}

	bool Session::SureReviver(const RosterMember& aMember) const
	{
		constexpr uint32_t kDruid = 5, kTroubadour = 73;
		if (aMember.Profession == 0) { return false; }
		return aMember.Elite == kDruid || aMember.Elite == kTroubadour || aMember.SeenGroups != 0;
	}

	void Session::SetBench(uint16_t aBench)
	{
		uint16_t bench = Share::BenchFromName(Share::BenchName(aBench));
		if (bench != m_BenchGroup) { m_LastBenched = 0; }
		m_BenchGroup = bench;
	}

	bool Session::IsBench(uint16_t aGroup, const std::string& aMover) const
	{
		if (m_BenchGroup == 0 || aGroup == 0) { return false; }
		if (m_BenchGroup == Share::kBenchLast)
		{
			uint16_t last = 0;
			for (const auto& [account, group] : m_Subgroups) { last = std::max(last, group); }
			bool emptiedBench = aGroup > last && aGroup == m_LastBenched;
			if (aGroup != last && !emptiedBench) { return false; }
		}
		else if (aGroup != m_BenchGroup) { return false; }

		for (const std::string& other : m_Tracker.Order())
		{
			if (other != aMover && SubgroupOf(other) == aGroup) { return false; }
		}
		return true;
	}

	void Session::SetSubstitutes(bool aEnabled)
	{
		m_Substitutes = aEnabled;
		if (!aEnabled)
		{
			m_Vacancies.clear();
			m_Arrivals.clear();
		}
	}

	void Session::DropFromOrder(const std::string& aAccount, uint16_t aOpenFor, uint64_t aNowMs)
	{
		const std::vector<std::string>& order = m_Tracker.Order();
		auto it = std::find(order.begin(), order.end(), aAccount);
		if (it == order.end()) { return; }
		size_t place = static_cast<size_t>(it - order.begin());
		bool precast = std::find(m_Precast.begin(), m_Precast.end(), aAccount) != m_Precast.end();
		bool open = m_Substitutes && aOpenFor != 0;

		uint32_t ahead = 0;
		for (const Vacancy& vacancy : m_Vacancies) { if (vacancy.Index == place) { ahead++; } }
		for (Vacancy& vacancy : m_Vacancies)
		{
			if (vacancy.Index <= place) { continue; }
			if (vacancy.Index == place + 1) { vacancy.Tie += ahead + (open ? 1 : 0); }
			vacancy.Index--;
		}

		bool wasLastUser = (aAccount == m_Tracker.LastOrderedUser());
		m_Tracker.RemoveFromOrder(aAccount);
		std::string newAnchor = m_Tracker.LastOrderedUser();
		for (Vacancy& vacancy : m_Vacancies)
		{
			if (vacancy.WasLastUser && vacancy.LastUserAnchor == aAccount)
			{
				vacancy.LastUserAnchor = newAnchor;
			}
		}
		std::erase(m_Precast, aAccount);
		std::erase_if(m_Vacancies, [&](const Vacancy& aVacancy) { return aVacancy.Account == aAccount; });
		if (open)
		{
			auto member = m_Roster.find(aAccount);
			uint32_t profession = member == m_Roster.end() ? 0 : member->second.Profession;
			m_Vacancies.push_back(Vacancy{ aAccount, aOpenFor, profession, aNowMs, place, ahead, precast, wasLastUser, newAnchor });
		}
	}

	void Session::FillPlace(size_t aIndex, const std::string& aAccount)
	{
		Vacancy filled = m_Vacancies[aIndex];
		m_Vacancies.erase(m_Vacancies.begin() + static_cast<std::ptrdiff_t>(aIndex));
		m_Tracker.InsertIntoOrder(filled.Index, aAccount);
		if (filled.WasLastUser && m_Tracker.LastOrderedUser() == filled.LastUserAnchor)
		{
			m_Tracker.SetLastOrderedUser(aAccount);
		}
		if (filled.Precast && std::find(m_Precast.begin(), m_Precast.end(), aAccount) == m_Precast.end())
		{
			m_Precast.push_back(aAccount);
		}
		for (Vacancy& vacancy : m_Vacancies)
		{
			if (vacancy.Index > filled.Index) { vacancy.Index++; }
			else if (vacancy.Index == filled.Index && vacancy.Tie > filled.Tie)
			{
				vacancy.Index++;
				vacancy.Tie -= filled.Tie + 1;
			}
		}
		std::erase_if(m_Arrivals, [&](const Arrival& aArrival) { return aArrival.Account == aAccount; });
		m_Reported.erase(aAccount);
	}

	bool Session::ReclaimPlace(const std::string& aAccount, uint64_t aNowMs, uint16_t aSubgroup)
	{
		if (InOrder(aAccount)) { return false; }
		for (size_t i = 0; i < m_Vacancies.size(); i++)
		{
			const Vacancy& vacancy = m_Vacancies[i];
			if (vacancy.Account != aAccount || vacancy.TimeMs + kSubstituteWindowMs < aNowMs) { continue; }
			if (aSubgroup != 0 && vacancy.Subgroup != aSubgroup) { continue; }
			int standing = SelfStanding(aNowMs);
			FillPlace(i, aAccount);
			Notify(NoticeKind::Returned, aAccount, Named(aAccount) + " is back in their place" +
				StandingChange(standing, SelfStanding(aNowMs)));
			return true;
		}
		return false;
	}

	void Session::MatchSubstitutes(uint64_t aNowMs)
	{
		auto stale = [aNowMs](uint64_t aTimeMs) { return aTimeMs + kSubstituteWindowMs < aNowMs; };
		std::erase_if(m_Vacancies, [&](const Vacancy& aVacancy) { return stale(aVacancy.TimeMs) || InOrder(aVacancy.Account); });
		std::erase_if(m_Arrivals, [&](const Arrival& aArrival) { return stale(aArrival.TimeMs); });

		auto professionOf = [this](const std::string& aAccount)
			{
				auto it = m_Roster.find(aAccount);
				return it == m_Roster.end() ? 0u : it->second.Profession;
			};

		for (size_t i = 0; i < m_Vacancies.size(); )
		{
			const Vacancy vacancy = m_Vacancies[i];

			auto sure = [this](const std::string& aAccount)
				{
					auto member = m_Roster.find(aAccount);
					return member != m_Roster.end() && SureReviver(member->second);
				};
			std::vector<std::string> candidates;
			for (const Arrival& arrival : m_Arrivals)
			{
				if (arrival.Subgroup != vacancy.Subgroup || SubgroupOf(arrival.Account) != vacancy.Subgroup ||
					InOrder(arrival.Account) || !sure(arrival.Account)) {
					continue;
				}
				candidates.push_back(arrival.Account);
			}
			bool offBench = candidates.empty();
			if (offBench)
			{
				for (const Arrival& arrival : m_Arrivals)
				{
					if (!arrival.FromBench || InOrder(arrival.Account) || !sure(arrival.Account)) { continue; }
					candidates.push_back(arrival.Account);
				}
			}
			if (candidates.empty()) { i++; continue; }

			int holes = 0, sameHoles = 0;
			for (const Vacancy& other : m_Vacancies)
			{
				if (!offBench && other.Subgroup != vacancy.Subgroup) { continue; }
				holes++;
				if (other.Profession == vacancy.Profession) { sameHoles++; }
			}

			std::string pick;
			if (candidates.size() == 1 && holes == 1) { pick = candidates[0]; }
			else
			{
				std::vector<std::string> same;
				for (const std::string& candidate : candidates)
				{
					if (professionOf(candidate) == vacancy.Profession) { same.push_back(candidate); }
				}
				if (same.size() == 1 && sameHoles == 1) { pick = same[0]; }
				else if (static_cast<int>(candidates.size()) >= holes)
				{
					uint16_t group = vacancy.Subgroup;
					std::string names;
					for (const Vacancy& other : m_Vacancies)
					{
						if (offBench || other.Subgroup == group) { names += (names.empty() ? "" : ", ") + DisplayAccount(other.Account); }
					}
					Notify(NoticeKind::Substituted, vacancy.Account, "Can't tell who replaces " + names +
						", add them by hand");
					bool all = offBench;
					std::erase_if(m_Vacancies, [group, all](const Vacancy& aOther) { return all || aOther.Subgroup == group; });
					std::erase_if(m_Arrivals, [group, all](const Arrival& aOther) { return all || aOther.Subgroup == group; });
					i = 0;
					continue;
				}
				else { i++; continue; }
			}

			int standing = SelfStanding(aNowMs);
			FillPlace(i, pick);
			Notify(NoticeKind::Substituted, pick, Named(pick) + " took the place of " + DisplayAccount(vacancy.Account) +
				StandingChange(standing, SelfStanding(aNowMs)));
			i = 0;
		}
	}

	FightStats::Chance Session::ChanceNow(uint64_t aTimeMs) const
	{
		FightStats::Chance chance;
		TurnView turn = m_Tracker.GetTurn(aTimeMs);
		if (turn.UpIndex >= 0) { chance.UpAccount = turn.Rows[turn.UpIndex].Account; }
		for (const OrderRow& row : turn.Rows)
		{
			if (row.Status != Eligibility::Ready) { continue; }
			ReviveGroup group = ReviveGroup::Count;
			if (row.Player != nullptr && !row.Player->Skills.empty()) { group = row.Player->Skills.front().Group; }
			uint8_t targets = group == ReviveGroup::Count ? 0 : GroupTargets(group);
			chance.Capacity += targets > 0 ? targets : 1;
		}
		return chance;
	}

	void Session::TakeAttributions()
	{
		for (Attribution& attribution : m_Tracker.TakeAttributions())
		{
			m_Stats.OnRevived(attribution.TimeMs, attribution.Reviver);
			m_Attributions.push_back(std::move(attribution));
		}
		constexpr size_t kKeep = 32;
		if (m_Attributions.size() > kKeep) { m_Attributions.erase(m_Attributions.begin(), m_Attributions.end() - kKeep); }
	}

	void Session::SettleUps(uint64_t aNowMs)
	{
		constexpr uint64_t kSameUpMs = 1500;
		for (size_t i = 0; i < m_PendingUps.size(); )
		{
			const PendingUp& up = m_PendingUps[i];
			if (aNowMs < up.ArrivedMs + kUpSettleMs) { i++; continue; }
			std::string reviver;
			for (const Attribution& attribution : m_Attributions)
			{
				uint64_t apart = attribution.TimeMs > up.TimeMs ? attribution.TimeMs - up.TimeMs : up.TimeMs - attribution.TimeMs;
				if (attribution.Revived == up.Account && apart <= kSameUpMs) { reviver = attribution.Reviver; break; }
			}
			m_Stats.OnUp(up.TimeMs, up.Account, reviver);
			m_PendingUps.erase(m_PendingUps.begin() + static_cast<std::ptrdiff_t>(i));
		}
	}

	void Session::MatchIllusion(uint64_t aTimeMs, const std::string& aAccount, bool aIsCast)
	{
		constexpr uint64_t kSameInstantMs = 50;
		constexpr uint64_t kKeepMs = 2000;
		constexpr uint64_t kLengthMs = 15000;
		constexpr int      kTargets = 3;
		auto stale = [aTimeMs](const RecentEvent& aEvent) { return aEvent.TimeMs + kKeepMs < aTimeMs; };
		std::erase_if(m_RecentIllusionCasts, stale);
		std::erase_if(m_RecentGotUp, stale);
		auto sameInstant = [aTimeMs](uint64_t aOther) { return (aOther > aTimeMs ? aOther - aTimeMs : aTimeMs - aOther) <= kSameInstantMs; };

		if (aIsCast)
		{
			int targets = 0;
			for (const RecentEvent& up : m_RecentGotUp)
			{
				if (targets == kTargets || !sameInstant(up.TimeMs) || up.Account == aAccount) { continue; }
				m_Illusions[up.Account] = IllusionState{ aTimeMs + kLengthMs, aAccount };
				targets++;
			}
			m_RecentIllusionCasts.push_back(RecentEvent{ aTimeMs, aAccount });
			return;
		}

		for (const RecentEvent& cast : m_RecentIllusionCasts)
		{
			if (!sameInstant(cast.TimeMs) || cast.Account == aAccount) { continue; }
			m_Illusions[aAccount] = IllusionState{ cast.TimeMs + kLengthMs, cast.Account };
			break;
		}
		m_RecentGotUp.push_back(RecentEvent{ aTimeMs, aAccount });
	}

	bool Session::SelfCanRevive(uint64_t aNowMs) const
	{
		if (m_SelfAccount.empty()) { return false; }
		auto member = m_Roster.find(m_SelfAccount);
		if (member == m_Roster.end() || !IsReviveProfession(member->second.Profession)) { return false; }
		const PlayerStatus* self = m_Tracker.FindPlayer(m_SelfAccount);
		if (self == nullptr) { return true; }
		if (self->Away || self->Life != LifeState::Alive) { return false; }
		if (self->Skills.empty()) { return true; }
		for (const SkillStatus& skill : self->Skills)
		{
			bool stuck = skill.State == SkillState::Casting && aNowMs > skill.CastStartMs + Tracker::kStuckCastMs;
			if (skill.State == SkillState::Casting && !stuck) { return false; }
			if (skill.State != SkillState::Ready && skill.ReadyAtMs > aNowMs) { return false; }
		}
		return true;
	}

	void Session::OnSelfLeftSquad()
	{
		if (m_Tracker.Order().empty()) { return; }
		m_Tracker.SetOrder({});
		m_PendingLeaves.clear();
		m_Reported.clear();
		m_Vacancies.clear();
		m_Arrivals.clear();
		m_Subgroups.clear();
		m_BenchGroup = 0;
		m_LastBenched = 0;
		ClearRequest();
		DismissShare();
		Notify(NoticeKind::OrderCleared, m_SelfAccount, "You left the squad: revive order cleared");
	}

	void Session::Tick(uint64_t aNowMs)
	{
		std::erase_if(m_Illusions, [aNowMs](const auto& aEntry) { return aEntry.second.EndsAt <= aNowMs; });
		std::erase_if(m_MinionBoons, [aNowMs](const auto& aEntry) { return aEntry.second.FirstMs + 10000 < aNowMs; });
		if (!m_Vacancies.empty()) { MatchSubstitutes(aNowMs); }

		// Fallback for genuinely dropped CBTS_ANIMATIONSTOP packets:
		// Wait for squad feed delay (2650 ms) + 2x base cast time (covers Slow/Chill) + 1500 ms jitter,
		// so every real completion or cancel still resolves via CBTS_ANIMATIONSTOP first (and stays under Tracker::kStuckCastMs = 10s).
		struct TimedOutCast
		{
			std::string Account;
			ReviveGroup Group;
			uint64_t    FinishMs;
		};
		std::vector<TimedOutCast> timedOut;
		for (const auto& [account, member] : m_Roster)
		{
			if (!member.OnMap) { continue; }
			const PlayerStatus* status = m_Tracker.FindPlayer(account);
			if (status == nullptr || status->Life != LifeState::Alive || status->Away) { continue; }
			for (const SkillStatus& skill : status->Skills)
			{
				if (skill.State == SkillState::Casting && skill.CastStartMs != 0)
				{
					const ReviveSkill* primary = PrimarySkillForGroup(skill.Group);
					uint64_t castMs = primary ? primary->CastMs : 1250;
					uint64_t thresholdMs = kSquadFeedDelayMs + castMs * 2 + 1500;
					if (aNowMs >= skill.CastStartMs + thresholdMs)
					{
						uint64_t finishMs = skill.CastStartMs + castMs;
						if (finishMs > aNowMs) { finishMs = aNowMs; }
						timedOut.push_back(TimedOutCast{ account, skill.Group, finishMs });
					}
				}
			}
		}
		for (const TimedOutCast& cast : timedOut)
		{
			RecordBackupSkillUse(cast.FinishMs, cast.Account, cast.Group);
			if (!m_IllusionApplySeen && cast.Group == ReviveGroup::IllusionOfLife)
			{
				MatchIllusion(cast.FinishMs, cast.Account, true);
			}
		}

		// Settle deferred unpatched-ArcDPS signet passive removals that survived 500 ms without going down/away/out of combat.
		for (size_t i = 0; i < m_PendingSignets.size(); )
		{
			const PendingSignet& pending = m_PendingSignets[i];
			if (aNowMs < pending.ArrivedMs + kSignetConfirmMs) { i++; continue; }
			const RosterMember* member = FindMember(pending.Account);
			const PlayerStatus* status = m_Tracker.FindPlayer(pending.Account);
			if (!m_AnimationEventsSeen && member != nullptr && member->OnMap && member->InCombat &&
				(status == nullptr || (status->Life == LifeState::Alive && !status->Away)))
			{
				RecordBackupSkillUse(pending.EventMs, pending.Account, pending.Group);
			}
			m_PendingSignets.erase(m_PendingSignets.begin() + static_cast<std::ptrdiff_t>(i));
		}

		SettleUps(aNowMs);
		if (m_CombatSinceMs == 0)
		{
			if (m_OutOfCombatSinceMs == 0) { m_OutOfCombatSinceMs = aNowMs; }
			if (aNowMs >= m_OutOfCombatSinceMs + kRotationResetMs)
			{
				m_Tracker.ResetRotation();
				if (m_Stats.Active())
				{
					FightStat fight;
					if (m_Stats.Close(aNowMs, m_FightNumber + 1, fight) && fight.Downs > 0)
					{
						m_FightNumber++;
						m_Fights.push_back(fight);
						if (m_Fights.size() > kKeepFights) { m_Fights.erase(m_Fights.begin()); }
						Notify(NoticeKind::FightSummary, {}, "Fight " + std::to_string(fight.Number) + ": " + fight.Summary());
					}
				}
			}
		}

		if (m_ResyncAtMs != 0 && aNowMs >= m_ResyncAtMs)
		{
			m_ResyncAtMs = 0;
			if (m_HasRoles) { return; }
			for (const std::string& account : m_Tracker.Order())
			{
				auto it = m_Roster.find(account);
				if (it == m_Roster.end() || it->second.OnMap || it->second.IsSelf || m_Reported.count(account)) { continue; }
				Notify(NoticeKind::LeftMap, account, Named(account) + " left while you were loading");
				m_Reported[account] = true;
			}
		}

		while (!m_PendingLeaves.empty() && m_PendingLeaves.front().TimeMs + kLeaveGraceMs <= aNowMs)
		{
			PendingLeave leave = m_PendingLeaves.front();
			m_PendingLeaves.pop_front();
			if (m_LastSelfLeaveMs + kSelfLeaveSlackMs >= leave.TimeMs && m_LastSelfLeaveMs <= leave.TimeMs + kLeaveGraceMs) { continue; }

			auto it = m_Roster.find(leave.Account);
			if (it == m_Roster.end() || it->second.OnMap || !InOrder(leave.Account) || m_Reported.count(leave.Account)) { continue; }
			Notify(NoticeKind::LeftMap, leave.Account, Named(leave.Account) + " left the map" +
				StandingChange(leave.OurStanding, SelfStanding(aNowMs)));
			m_Reported[leave.Account] = true;
		}
	}

	void Session::SetOrder(std::vector<std::string> aAccounts)
	{
		if (aAccounts != m_Tracker.Order()) { m_Vacancies.clear(); }
		m_Tracker.SetOrder(std::move(aAccounts));
		m_OrderFrom.clear();
	}

	void Session::SetPrecast(std::vector<std::string> aAccounts)
	{
		m_Precast = std::move(aAccounts);
	}

	void Session::SetAnswerRule(AnswerRule aRule)
	{
		m_AnswerRule = aRule;
	}

	void Session::SetShareRules(bool aFromLeaders, bool aFromAnyone)
	{
		m_ShareFromLeaders = aFromLeaders;
		m_ShareFromAnyone = aFromAnyone;
	}

	void Session::OnChatMessage(const std::string& aAccount, const std::string& aText, uint64_t aNowMs)
	{
		Share::Message message = Share::Parse(aText);
		if (message.What == Share::Kind::None) { return; }
		bool ours = !aAccount.empty() && aAccount == m_SelfAccount;

		std::string name = DisplayAccount(aAccount);
		if (message.What == Share::Kind::Remove)
		{
			std::erase_if(m_Requests, [&](const JoinRequest& aRequest) { return aRequest.Account == aAccount; });
			if (!InOrder(aAccount)) { return; }
			int standing = SelfStanding(aNowMs);
			std::string named = Named(aAccount);
			DropFromOrder(aAccount);
			Notify(NoticeKind::LeftSquad, aAccount, named + " asked to be taken out of the order" +
				StandingChange(standing, SelfStanding(aNowMs)));
			return;
		}
		if (message.What == Share::Kind::Add)
		{
			if (ours || !AnswersRequests()) { return; }
			auto member = m_Roster.find(aAccount);
			if (member == m_Roster.end() || !member->second.InSquad) { return; }
			if (InOrder(aAccount)) { return; }

			auto waiting = std::find_if(m_Requests.begin(), m_Requests.end(),
				[&](const JoinRequest& aRequest) { return aRequest.Account == aAccount; });
			if (waiting != m_Requests.end())
			{
				waiting->Place = message.Place;
				waiting->TimeMs = aNowMs;
			}
			else
			{
				if (m_Requests.size() >= kMaxRequests) { m_Requests.pop_front(); }
				m_Requests.push_back(JoinRequest{ aAccount, message.Place, aNowMs });
			}

			uint64_t& announced = m_AskedNoticeMs[aAccount];
			if (aNowMs >= announced + kAskAgainMs || announced == 0)
			{
				announced = aNowMs;
				std::string where = message.Place > 0 ? " at " + std::to_string(message.Place) + "." : "";
				Notify(NoticeKind::ShareRequested, aAccount, name + " asked to be in the revive order" + where);
			}
			return;
		}

		std::vector<RosterMember> roster;
		roster.reserve(m_Roster.size());
		for (const auto& [account, member] : m_Roster) { roster.push_back(member); }
		Share::Resolved resolved = Share::Resolve(message.Entries, roster);
		if (resolved.Accounts.empty()) { return; }

		if (ours)
		{
			if (resolved.Accounts == m_Tracker.Order() && resolved.Precast == m_Precast && message.Bench == m_BenchGroup) { return; }
			int before = SelfPlace();
			SetOrder(resolved.Accounts);
			SetPrecast(resolved.Precast);
			SetBench(message.Bench);
			Notify(NoticeKind::ShareApplied, m_SelfAccount, "using the revive order you pasted (" +
				std::to_string(resolved.Accounts.size()) + " players)" + PlaceChange(before));
			return;
		}

		SquadRole role = SquadRole::Unknown;
		if (auto it = m_Roster.find(aAccount); it != m_Roster.end()) { role = it->second.Role; }

		std::string what = name + " shared a revive order (" + std::to_string(resolved.Accounts.size()) + " players)";
		if (!resolved.Unknown.empty()) { what += ", " + std::to_string(resolved.Unknown.size()) + " not in the squad"; }

		bool trusted = m_ShareFromAnyone ||
			(m_ShareFromLeaders && (role == SquadRole::Leader || role == SquadRole::Lieutenant));
		ClearRequest();

		if (trusted)
		{
			int before = SelfPlace();
			SetOrder(resolved.Accounts);
			SetPrecast(resolved.Precast);
			SetBench(message.Bench);
			m_OrderFrom = aAccount;
			m_HasShare = false;
			Notify(NoticeKind::ShareApplied, aAccount, what + PlaceChange(before));
			return;
		}

		m_Share = SharedOrder{ aAccount, role, resolved.Accounts, resolved.Precast, resolved.Unknown, SelfPlace(), 0, aNowMs,
			message.Bench };
		auto mine = std::find(resolved.Accounts.begin(), resolved.Accounts.end(), m_SelfAccount);
		m_Share.OurPlaceThen = mine == resolved.Accounts.end() ? 0
			: static_cast<int>(mine - resolved.Accounts.begin()) + 1;
		m_HasShare = true;
		Notify(NoticeKind::ShareOffered, aAccount, what);
	}

	void Session::AcceptShare()
	{
		if (!m_HasShare) { return; }
		int before = SelfPlace();
		SetOrder(m_Share.Accounts);
		SetPrecast(m_Share.Precast);
		SetBench(m_Share.Bench);
		m_OrderFrom = m_Share.From;
		m_HasShare = false;
		Notify(NoticeKind::ShareApplied, m_Share.From, "using " + DisplayAccount(m_Share.From) + "'s revive order (" +
			std::to_string(m_Share.Accounts.size()) + " players)" + PlaceChange(before));
	}

	void Session::DismissShare()
	{
		m_HasShare = false;
		m_Share = SharedOrder{};
	}

	void Session::ClearRequest(const std::string& aAccount)
	{
		if (aAccount.empty()) { m_Requests.clear(); return; }
		std::erase_if(m_Requests, [&](const JoinRequest& aRequest) { return aRequest.Account == aAccount; });
	}

	bool Session::AnswersRequests() const
	{
		if (m_AnswerRule == AnswerRule::Never) { return false; }
		if (m_AnswerRule == AnswerRule::Always) { return true; }
		if (!m_Tracker.Order().empty()) { return OrderIsOurs(); }

		auto self = m_Roster.find(m_SelfAccount);
		if (self == m_Roster.end()) { return false; }
		if (self->second.Role == SquadRole::Leader) { return true; }
		if (self->second.Role != SquadRole::Lieutenant) { return false; }
		return std::none_of(m_Roster.begin(), m_Roster.end(), [](const auto& aEntry)
			{
				return aEntry.second.Role == SquadRole::Leader && aEntry.second.InSquad;
			});
	}

	SessionView Session::GetView(uint64_t aNowMs) const
	{
		SessionView view;
		view.HasShare = m_HasShare;
		view.Share = m_Share;
		if (AnswersRequests())
		{
			for (const JoinRequest& request : m_Requests)
			{
				if (aNowMs < request.TimeMs + kRequestShowMs && !InOrder(request.Account)) { view.Requests.push_back(request); }
			}
		}
		view.Turn = m_Tracker.GetTurn(aNowMs);
		view.BackupIndex = view.Turn.BackupIndex;
		view.Order = m_Tracker.Order();
		view.Precast = m_Precast;
		view.Bench = m_BenchGroup;
		view.SelfAccount = m_SelfAccount;
		view.SquadInCombat = m_CombatSinceMs != 0;
		view.NowMs = aNowMs;
		view.SelfCanRevive = SelfCanRevive(aNowMs);
		for (const auto& [account, illusion] : m_Illusions)
		{
			if (account == m_SelfAccount || illusion.EndsAt <= aNowMs) { continue; }
			bool ourCast = !m_SelfAccount.empty() && illusion.Caster == m_SelfAccount;
			view.Illusions.push_back(IllusionTarget{ account, illusion.EndsAt - aNowMs, ourCast });
		}
		std::sort(view.Illusions.begin(), view.Illusions.end(),
			[](const IllusionTarget& a, const IllusionTarget& b) { return a.EndsInMs < b.EndsInMs; });

		view.Roster.reserve(m_Roster.size());
		for (const auto& [account, member] : m_Roster) { view.Roster.push_back(member); }
		std::sort(view.Roster.begin(), view.Roster.end(), [](const RosterMember& a, const RosterMember& b)
			{
				bool aRevive = IsReviveProfession(a.Profession), bRevive = IsReviveProfession(b.Profession);
				if (aRevive != bRevive) { return aRevive; }
				return LessNoCase(a.Account, b.Account);
			});
		return view;
	}

	std::vector<Notice> Session::TakeNotices()
	{
		std::vector<Notice> notices;
		notices.swap(m_Notices);
		if (notices.size() > kMaxSeparateNotices)
		{
			std::string text = std::to_string(notices.size()) + " players in the order changed:";
			for (const Notice& notice : notices) { text += " " + notice.Text + ";"; }
			text.pop_back();
			notices.assign(1, Notice{ notices.front().Kind, "", text });
		}
		return notices;
	}
}