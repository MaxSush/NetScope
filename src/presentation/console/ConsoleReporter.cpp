#include "ConsoleReporter.h"

#include <config/Config.h>
#include <format/ByteFormatter.h>
#include <model/FlowState.h>
#include <model/Protocol.h>

#include <fmt/format.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <iostream>
#include <vector>

namespace netscope::presentation
{
	ConsoleReporter::ConsoleReporter(ProcessAggregator& processAggregator, flow::FlowManager& flowManager, const hostname::DnsCache* dnsCache)
		: m_processAggregator(processAggregator),
		 m_flowManager(flowManager),
		 m_dnsCache(dnsCache)
	{
	}

	ConsoleReporter::~ConsoleReporter()
	{
		RestoreTerminal();
	}

	void ConsoleReporter::InitializeSession()
	{
		if (::isatty(STDOUT_FILENO) != 0 && !m_altScreenActive.exchange(true, std::memory_order_acq_rel))
		{
			std::cout << "\033[?1049h\033[?25l\033[2J\033[H" << std::flush;
		}
	}

	void ConsoleReporter::RestoreTerminal()
	{
		if (m_altScreenActive.exchange(false, std::memory_order_acq_rel))
		{
			std::cout << "\033[?25h\033[?1049l" << std::flush;
		}
	}

	void ConsoleReporter::Report(const ConsoleStatusSnapshot& status)
	{
		const auto& cfg = Config::Get();
		const bool isTty = (::isatty(STDOUT_FILENO) != 0);

		size_t maxProcRows = cfg.consoleMaxRows;
		if (isTty)
		{
			struct winsize ws{};
			if (::ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0)
			{
				const size_t reservedRows = cfg.consoleShowFlows ? 14 : 6;
				const size_t availRows = (ws.ws_row > reservedRows) ? (ws.ws_row - reservedRows) : 3;
				maxProcRows = std::min(maxProcRows, std::max<size_t>(3, availRows));
			}
		}

		std::string frame = RenderFrame(status, maxProcRows, cfg.consoleShowFlows, isTty);
		std::cout << frame << std::flush;
	}

	std::string ConsoleReporter::RenderFrame(const ConsoleStatusSnapshot& status, size_t maxProcessRows, bool showFlows, bool ansi)
	{
		auto flows = m_flowManager.GetSnapshot();
		std::vector<flow::ProcessView> processes = m_processAggregator.Aggregate(flows);

		const auto now = Steady_Clock::now();
		double dt = 1.0;
		if (m_hasLastReport)
		{
			dt = std::max(0.05, std::chrono::duration<double>(now - m_lastReportTime).count());
		}

		std::unordered_map<ProcessRateKey, PrevSample, ProcessRateKeyHash> nextStats;
		nextStats.reserve(processes.size());

		std::unordered_map<pid_t, std::string> pidToName;
		pidToName.reserve(processes.size());

		std::vector<RenderedProcess> rows;
		rows.reserve(processes.size());

		size_t activeFlows = 0;
		size_t idleFlows = 0;
		uint64_t totalUpRate = 0;
		uint64_t totalDownRate = 0;
		uint64_t totalUpBytes = 0;
		uint64_t totalDownBytes = 0;

		for (auto& proc : processes)
		{
			activeFlows += proc.activeConnections;
			idleFlows += proc.idleConnections;
			totalUpBytes += proc.statistics.uploadBytes;
			totalDownBytes += proc.statistics.downloadBytes;

			ProcessRateKey key{ proc.pid, proc.startTime };
			uint64_t upRate = 0;
			uint64_t downRate = 0;

			if (m_hasLastReport)
			{
				if (auto prevIt = m_prevStats.find(key); prevIt != m_prevStats.end())
				{
					const uint64_t dUp = (proc.statistics.uploadBytes >= prevIt->second.uploadBytes)
						? (proc.statistics.uploadBytes - prevIt->second.uploadBytes)
						: 0;
					const uint64_t dDown = (proc.statistics.downloadBytes >= prevIt->second.downloadBytes)
						? (proc.statistics.downloadBytes - prevIt->second.downloadBytes)
						: 0;
					upRate = static_cast<uint64_t>(static_cast<double>(dUp) / dt);
					downRate = static_cast<uint64_t>(static_cast<double>(dDown) / dt);
				}
			}

			totalUpRate += upRate;
			totalDownRate += downRate;

			nextStats.emplace(key, PrevSample{ proc.statistics.uploadBytes, proc.statistics.downloadBytes });
			pidToName.emplace(proc.pid, proc.exited ? (proc.processName + "*") : proc.processName);
			rows.push_back(RenderedProcess{ std::move(proc), upRate, downRate });
		}

		m_prevStats = std::move(nextStats);
		m_lastReportTime = now;
		m_hasLastReport = true;

		std::sort(rows.begin(), rows.end(), [](const RenderedProcess& a, const RenderedProcess& b)
			{
				const uint64_t rateA = a.upRate + a.downRate;
				const uint64_t rateB = b.upRate + b.downRate;
				if (rateA != rateB)
				{
					return rateA > rateB;
				}
				const uint64_t bytesA = a.view.statistics.uploadBytes + a.view.statistics.downloadBytes;
				const uint64_t bytesB = b.view.statistics.uploadBytes + b.view.statistics.downloadBytes;
				if (bytesA != bytesB)
				{
					return bytesA > bytesB;
				}
				return a.view.pid < b.view.pid;
			});

		std::string captureState = status.captureDegraded
			? fmt::format("DEGRADED(u={},k={})", status.userspaceDrops, status.kernelDrops)
			: "OK";

		std::string out;
		out.reserve(4096);
		auto appendLine = [&](const std::string& line)
		{
			out.append(line);
			out.append(ansi ? "\033[K\n" : "\n");
		};

		if (ansi)
		{
			out.append("\033[H");
		}

		appendLine(fmt::format(
			"NetScope Lite | Uptime {} | Procs: {} | Flows: {} act, {} idl | Capture: {} | DB: {} | IPC: {}",
			FormatDuration(status.uptimeMs),
			rows.size(),
			activeFlows,
			idleFlows,
			captureState,
			status.persistenceHealth ? status.persistenceHealth : "N/A",
			status.ipcClients));

		appendLine(fmt::format(
			"Total: UP {}/s ({})   DOWN {}/s ({})",
			ByteFormatter::Format(totalUpRate),
			ByteFormatter::Format(totalUpBytes),
			ByteFormatter::Format(totalDownRate),
			ByteFormatter::Format(totalDownBytes)));

		appendLine("");

		appendLine(fmt::format(
			"{:<8} {:<18} {:>7} {:>13} {:>13} {:>12} {:>12}  {:<10}",
			"PID",
			"PROCESS",
			"ACT/IDL",
			"UP/s",
			"DOWN/s",
			"TOTAL UP",
			"TOTAL DOWN",
			"IFACE"));
		appendLine(std::string(100, '-'));

		const size_t limit = (maxProcessRows == 0) ? 15 : maxProcessRows;
		if (rows.empty())
		{
			appendLine("  (waiting for network traffic...)");
		}
		else
		{
			const size_t count = std::min(rows.size(), limit);
			for (size_t i = 0; i < count; ++i)
			{
				const auto& r = rows[i];
				std::string procLabel = r.view.exited ? (r.view.processName + "*") : r.view.processName;
				std::string actIdl = fmt::format("{}/{}", r.view.activeConnections, r.view.idleConnections);

				appendLine(fmt::format(
					"{:<8} {:<18} {:>7} {:>13} {:>13} {:>12} {:>12}  {:<10}",
					r.view.pid,
					TruncateText(procLabel, 18),
					actIdl,
					ByteFormatter::Format(r.upRate) + "/s",
					ByteFormatter::Format(r.downRate) + "/s",
					ByteFormatter::Format(r.view.statistics.uploadBytes),
					ByteFormatter::Format(r.view.statistics.downloadBytes),
					ResolveIfaceName(r.view.ifindex)));
			}
			if (rows.size() > count)
			{
				appendLine(fmt::format("  ... and {} more process(es)", rows.size() - count));
			}
		}

		if (showFlows)
		{
			std::vector<const flow::FlowSnapshot*> liveFlows;
			liveFlows.reserve(flows.size());
			for (const auto& f : flows)
			{
				if (f.state != flow::FlowState::CLOSED)
				{
					liveFlows.push_back(&f);
				}
			}

			std::sort(liveFlows.begin(), liveFlows.end(), [](const flow::FlowSnapshot* a, const flow::FlowSnapshot* b)
				{
					const bool activeA = (a->state == flow::FlowState::ACTIVE);
					const bool activeB = (b->state == flow::FlowState::ACTIVE);
					if (activeA != activeB)
					{
						return activeA;
					}
					const uint64_t totalA = a->statistics.uploadBytes + a->statistics.downloadBytes;
					const uint64_t totalB = b->statistics.uploadBytes + b->statistics.downloadBytes;
					return totalA > totalB;
				});

			appendLine("");
			appendLine("Top Active Flows:");
			if (liveFlows.empty())
			{
				appendLine("  (no active flows)");
			}
			else
			{
				appendLine(fmt::format(
					"{:<6} {:<16} {:<36} {:<7} {:>21}  {:<10}",
					"PROTO", "PROCESS", "DESTINATION", "STATE", "UP / DOWN", "IFACE"));

				const size_t flowLimit = std::min<size_t>(liveFlows.size(), 5);
				for (size_t i = 0; i < flowLimit; ++i)
				{
					const auto* f = liveFlows[i];
					std::string procName = "pid:" + std::to_string(f->pid);
					if (auto pIt = pidToName.find(f->pid); pIt != pidToName.end())
					{
						procName = pIt->second;
					}

					std::string destStr;
					if (m_dnsCache)
					{
						if (auto host = m_dnsCache->Lookup(f->destination.address); host && !host->empty())
						{
							destStr = *host + ":" + std::to_string(f->destination.port);
						}
					}
					if (destStr.empty())
					{
						destStr = f->destination.ToString();
					}

					std::string upDown = ByteFormatter::Format(f->statistics.uploadBytes) +
						" / " + ByteFormatter::Format(f->statistics.downloadBytes);

					appendLine(fmt::format(
						"{:<6} {:<16} {:<36} {:<7} {:>21}  {:<10}",
						flow::ToProtocolString(f->protocol),
						TruncateText(procName, 16),
						TruncateText(destStr, 36),
						flow::ToFlowStateString(f->state),
						upDown,
						ResolveIfaceName(f->ifindex)));
				}
			}
		}

		if (ansi)
		{
			out.append("\033[J");
		}
		return out;
	}

	const std::string& ConsoleReporter::ResolveIfaceName(uint32_t ifindex)
	{
		static const std::string kDash = "-";
		if (ifindex == 0)
		{
			return kDash;
		}

		if (auto it = m_ifaceCache.find(ifindex); it != m_ifaceCache.end())
		{
			return it->second;
		}

		char nameBuf[IF_NAMESIZE]{};
		std::string resolved = (::if_indextoname(ifindex, nameBuf) != nullptr)
			? std::string(nameBuf)
			: std::to_string(ifindex);
		auto [insertedIt, ok] = m_ifaceCache.emplace(ifindex, std::move(resolved));
		(void)ok;
		return insertedIt->second;
	}

	std::string ConsoleReporter::FormatDuration(uint64_t uptimeMs)
	{
		const uint64_t totalSecs = uptimeMs / 1000;
		const uint64_t hours = totalSecs / 3600;
		const uint64_t mins = (totalSecs % 3600) / 60;
		const uint64_t secs = totalSecs % 60;
		return fmt::format("{:02}:{:02}:{:02}", hours, mins, secs);
	}

	std::string ConsoleReporter::TruncateText(const std::string& text, size_t maxLen)
	{
		if (text.size() <= maxLen)
		{
			return text;
		}
		if (maxLen <= 3)
		{
			return text.substr(0, maxLen);
		}
		return text.substr(0, maxLen - 3) + "...";
	}
}