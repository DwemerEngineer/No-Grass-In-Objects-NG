#pragma once

namespace GrassControl::Events
{
	class MenuOpenCloseEventHandler final : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
	{
	public:
		RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent*, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override;
	};

	class CellFullyLoadedEventHandler final : public RE::BSTEventSink<RE::TESCellFullyLoadedEvent>
	{
	public:
		RE::BSEventNotifyControl ProcessEvent(const RE::TESCellFullyLoadedEvent*, RE::BSTEventSource<RE::TESCellFullyLoadedEvent>*) override;
	};

	inline void Register()
	{
		static MenuOpenCloseEventHandler menuEvents;
		static CellFullyLoadedEventHandler cellEvents;

		RE::UI::GetSingleton()->AddEventSink(&menuEvents);
		RE::ScriptEventSourceHolder::GetSingleton()->AddEventSink(&cellEvents);
	}
}
