// Fore some info on how to use argh effectively see
// https://a4z.gitlab.io/blog/2019/04/30/Git-like-sub-commands-with-argh.html

#include <algorithm>
#include <argh.h>
#include <array>
#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <thread>

#include <mesytec-mvlc/mesytec-mvlc.h>
#include <mesytec-mvlc/mvlc_mvp.h>
#include <mesytec-mvlc/mvlc_impl_eth.h>
#include <mesytec-mvlc/mvlc_impl_usb.h>
#include <mesytec-mvlc/util/udp_sockets.h>
#include <mesytec-mvlc/util/env.hpp>
#include <yaml-cpp/emittermanip.h>
#include <yaml-cpp/yaml.h>

using namespace mesytec::mvlc;

std::pair<MVLC, std::error_code> make_and_connect_default_mvlc(argh::parser &parser)
{
    // try the standard params first
    auto mvlc = make_mvlc_from_standard_params(parser);

    if (!mvlc)
    {
        // try via the env variable
        if (auto envAddr = util::get_env_variable("MVLC_ADDRESS"))
            mvlc = make_mvlc(*envAddr);
    }

    if (!mvlc)
    {
        std::cerr << "Error: no MVLC to connect to\n";
        return std::pair<MVLC, std::error_code>();
    }

    if (parser["--mvlc-force-connect"])
        mvlc.setDisableTriggersOnConnect(true);

    if (parser["--always-check-stack-exec-status"])
        mvlc.setAlwaysCheckStackExecStatus(true);

    if (parser["--mvlc-keep-packet-allowance"])
        mvlc.setResetPacketAllowanceOnConnect(false);

    auto ec = mvlc.connect();

    if (ec)
    {
        std::cerr << fmt::format("Error connecting to MVLC {}: {}\n", mvlc.connectionInfo(),
                                 ec.message());
    }

    return std::make_pair(mvlc, ec);
}

struct CliContext;
struct Command;

#define DEF_EXEC_FUNC(name)                                                                        \
    int name(CliContext &ctx, const Command &self, int argc, const char **argv)

using Exec = std::function<DEF_EXEC_FUNC()>;

struct Command
{
    std::string name;
    std::string description;
    std::string help;
    Exec exec;
};

struct CommandNameLessThan
{
    bool operator()(const Command &first, const Command &second) const
    {
        return first.name < second.name;
    }
};

using Commands = std::set<Command, CommandNameLessThan>;

struct CliContext
{
    std::string generalHelp;
    Commands commands;
    argh::parser parser;
};

DEF_EXEC_FUNC(help_command)
{
    spdlog::trace("entered help_command()");
    trace_log_parser_info(ctx.parser, "help_command");

    if (ctx.parser["-a"] || ctx.parser["--all"] || ctx.parser[2].empty())
    {
        if (!ctx.parser[2].empty())
        {
            std::cerr << "Error: the '--all' option doesn't take any non-option arguments\n";
            return 1;
        }

        if (auto cmd = ctx.commands.find(Command{"list-commands"}); cmd != ctx.commands.end())
        {
            return cmd->exec(ctx, *cmd, argc, argv);
        }

        std::cerr << "Error: 'list-commands' command not found\n";
        return 1;
    }

    if (auto cmd = ctx.commands.find(Command{ctx.parser[2]}); cmd != ctx.commands.end())
    {
        std::cout << cmd->help;
        return 0;
    }

    std::cerr << fmt::format("Error: no such command '{}'\n", ctx.parser[2]);
    return 1;
}

static const Command HelpCommand = {
    .name = "help",
    .description = "Print general help or help for a specific command",
    .help = R"~(Print general help or help for a specific command.
)~",
    .exec = help_command,
};

inline std::ostream &print_command_list(std::ostream &out, const Commands &commands)
{
    out << "Commands:\n";
    for (const auto &cmd: commands)
    {
        out << fmt::format("    {:20} {}\n", cmd.name, cmd.description);
    }

    return out;
}

DEF_EXEC_FUNC(list_commands_command)
{
    spdlog::trace("entered list_commands_command()");
    trace_log_parser_info(ctx.parser, "list_commands_command");

    print_command_list(std::cout, ctx.commands);

    return 0;
}

static const Command ListCmdsCommand = {
    .name = "list-commands",
    .description = "List all registered commands",
    .help = R"~(Meta command to list all registered commands.
)~",
    .exec = list_commands_command,
};

DEF_EXEC_FUNC(mvlc_version_command)
{
    spdlog::trace("entered mvlc_version_command()");
    trace_log_parser_info(ctx.parser, "mvlc_version_command");

    auto [mvlc, ec] = make_and_connect_default_mvlc(ctx.parser);

    if (!mvlc || ec)
        return 1;

    std::cout << fmt::format("{}, hardwareId=0x{:04x}, firmwareRevision=0x{:04x}\n",
                             mvlc.connectionInfo(), mvlc.hardwareId(), mvlc.firmwareRevision());

    return 0;
}

static const Command MvlcVersionCommand = {
    .name = "version",
    .description = "Print MVLC hardware and firmware revisions",
    .help = R"~(print MVLC hardware and firmware revisions
)~",
    .exec = mvlc_version_command,
};

DEF_EXEC_FUNC(mvlc_stack_info_command)
{
    spdlog::trace("entered mvlc_stack_info_command()");
    trace_log_parser_info(ctx.parser, "mvlc_stack_info_command");

    static const unsigned AllStacks = std::numeric_limits<unsigned>::max();
    unsigned stackId = AllStacks;

    auto [mvlc, ec] = make_and_connect_default_mvlc(ctx.parser);

    if (!mvlc || ec)
        return 1;

    const auto StackCount = mvlc.getStackCount();

    if (!ctx.parser[2].empty())
    {
        if (!(ctx.parser(2) >> stackId))
        {
            std::cerr << "Error: invalid stackId given\n";
            return 1;
        }

        if (stackId >= mvlc.getStackCount())
        {
            std::cerr << fmt::format("Error: stackId={} is out of range\n", stackId);
            return 1;
        }
    }

    const unsigned stackMin = stackId >= StackCount ? 0 : stackId;
    const unsigned stackMax = stackId >= StackCount ? StackCount : stackId + 1;

    spdlog::trace("stack_info: stackMin={}, stackMax={}", stackMin, stackMax);

    struct StackInfoEntry
    {
        unsigned stackId;
        std::error_code ec;
        StackInfo stackInfo;
    };

    std::vector<StackInfoEntry> stackInfos;

    for (unsigned stackId = stackMin; stackId < stackMax; ++stackId)
    {
        auto [stackInfo, ec] = read_stack_info(mvlc, stackId);

        StackInfoEntry e;
        e.stackId = stackId;
        e.ec = ec;
        e.stackInfo = stackInfo;

        stackInfos.emplace_back(e);

        if (ec && ec != make_error_code(MVLCErrorCode::InvalidStackHeader))
        {
            std::cerr << fmt::format("Error reading stack info for stack#{}: {}\n", stackId,
                                     ec.message());
            return 1;
        }
    }

    for (const auto &entry: stackInfos)
    {
        const auto &stackId = entry.stackId;
        const auto &ec = entry.ec;
        const auto &stackInfo = entry.stackInfo;
        stacks::Trigger trigger{};
        trigger.value = stackInfo.triggerValue;

        if (ec == make_error_code(MVLCErrorCode::InvalidStackHeader))
        {

            std::cerr << fmt::format(
                "- stack#{:2} (trig@0x{:04x}, off@0x{:04x}): triggers=0x{:02x} ({}), offset={}, "
                "startAddress=0x{:04x}"
                ", empty stack (does not start with a StackStart (0xF3) header)\n",
                stackId, stackInfo.triggerAddress, stackInfo.offsetAddress, (u16)trigger.value,
                trigger_to_string(trigger), stackInfo.offset, stackInfo.startAddress);
            continue;
        }
        else if (!ec)
        {
            std::cout << fmt::format(
                "- stack#{:2} (trig@0x{:04x}, off@0x{:04x}): triggers=0x{:02x} ({}), offset={}, "
                "startAddress=0x{:04x}, len={}:\n",
                stackId, stackInfo.triggerAddress, stackInfo.offsetAddress, (u16)trigger.value,
                trigger_to_string(trigger), stackInfo.offset, stackInfo.startAddress,
                stackInfo.contents.size());

            for (auto &word: stackInfo.contents)
                std::cout << fmt::format("  0x{:08x}\n", word);
            std::cout << "--\n";

            auto stackBuilder = stack_builder_from_buffer(stackInfo.contents);
            for (const auto &cmd: stackBuilder.getCommands())
            {
                std::cout << "  " << to_string(cmd) << "\n";
            }
            std::cout << "\n";
        }
        else
        {
            std::cout << fmt::format("Error reading stack info for stack#{}: {}\n", stackId,
                                     ec.message());
            return 1;
        }
    }

    return 0;
}

static const Command MvlcStackInfoCommand = {
    .name = "stack_info",
    .description = "Read and print command stack info and contents",
    .help = unindent(
        R"~(usage: mvlc-cli stack_info [<stackId>]

    Read and print command stack info and contents. If no stackId is given all command
    stacks (stack0..15) are read.

options:

    <stackId>       Optional numeric stack id. Range 0..15.
)~"),
    .exec = mvlc_stack_info_command,
};

DEF_EXEC_FUNC(scanbus_command)
{
    spdlog::trace("entered mvlc_scanbus_command()");

    auto &parser = ctx.parser;
    parser.add_params({"--scan-begin", "--scan-end", "--probe-register", "--probe-amod",
                       "--probe-datawidth", "--stack-max-words"});
    parser.parse(argv);
    trace_log_parser_info(parser, "mvlc_scanbus_command");

    u16 scanBegin = 0x0u;
    u16 scanEnd = 0xffffu;
    u16 probeRegister = 0;
    u8 probeAmod = 0x09;
    VMEDataWidth probeDataWidth = VMEDataWidth::D16;
    // Maximum number of words to use for scanbus command stacks.
    u16 stackMaxWords = stacks::ImmediateStackReservedWords;
    std::string str;

    if (parser("--scan-begin") >> str)
    {
        try
        {
            scanBegin = std::stoul(str, nullptr, 0);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Error: could not parse address value for --scan-begin\n";
            return 1;
        }
    }

    if (parser("--scan-end") >> str)
    {
        try
        {
            scanEnd = std::stoul(str, nullptr, 0);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Error: could not parse address value for --scan-end\n";
            return 1;
        }
    }

    if (parser("--probe-register") >> str)
    {
        try
        {
            probeRegister = std::stoul(str, nullptr, 0);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Error: could not parse address value for --probe-register\n";
            return 1;
        }
    }

    if (parser("--probe-amod") >> str)
    {
        try
        {
            probeAmod = std::stoul(str, nullptr, 0);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Error: could not parse value for --probe-amod\n";
            return 1;
        }
    }

    if (parser("--probe-datawidth") >> str)
    {
        if (auto dw = parse_vme_datawidth(str))
        {
            probeDataWidth = *dw;
        }
        else
        {
            std::cerr << fmt::format("Error: invalid --probe-datawidth given: {}\n", str);
            return 1;
        }
    }

    if (parser("--stack-max-words") >> str)
    {
        if (auto val = parse_unsigned<u16>(str))
        {
            stackMaxWords = *val;
            if (stackMaxWords < 16 || stackMaxWords >= stacks::StackMemoryWords)
            {
                std::cerr << fmt::format("Error: --stack-max-words value is out of range\n");
                return 1;
            }
        }
    }

    if (scanEnd < scanBegin)
        std::swap(scanEnd, scanBegin);

    auto [mvlc, ec] = make_and_connect_default_mvlc(parser);

    if (!mvlc || ec)
        return 1;

    if (mvlc.firmwareRevision() < 0x0039)
    {
        std::cerr << fmt::format("Error: scanbus command requires MVLC firmware revision FW0039 or "
                                 "higher, found revision 0x{:04x}\n",
                                 mvlc.firmwareRevision());
        return 1;
    }

    std::cout << fmt::format(
        "scanbus scan range: [{:#06x}, {:#06x}), {} addresses, probeRegister={:#06x}"
        ", probeAmod={:#04x}, probeDataWidth={}, stackMaxWords={}\n",
        scanBegin, scanEnd, scanEnd - scanBegin, probeRegister, probeAmod,
        probeDataWidth == VMEDataWidth::D16 ? "d16" : "d32", stackMaxWords);

    using namespace scanbus;

    auto candidates = scan_vme_bus_for_candidates(mvlc, scanBegin, scanEnd, probeRegister,
                                                  probeAmod, probeDataWidth, stackMaxWords);

    size_t moduleCount = 0;

    if (!candidates.empty())
    {
        if (candidates.size() == 1)
            std::cout << fmt::format("Found {} module candidate address: {:#010x}\n",
                                     candidates.size(), fmt::join(candidates, ", "));
        else
            std::cout << fmt::format("Found {} module candidate addresses: {:#010x}\n",
                                     candidates.size(), fmt::join(candidates, ", "));

        for (auto addr: candidates)
        {
            VMEModuleInfo moduleInfo{};

            if (auto ec = read_module_info(mvlc, addr, moduleInfo))
            {
                std::cout << fmt::format("Error checking address {:#010x}: {}\n", addr,
                                         ec.message());
                continue;
            }

            auto msg =
                fmt::format("Found module at {:#010x}: hwId={:#06x}, fwId={:#06x}, type={}", addr,
                            moduleInfo.hwId, moduleInfo.fwId, moduleInfo.moduleTypeName());

            if (vme_modules::is_mdpp(moduleInfo.hwId))
                msg += fmt::format(", mdpp_fw_type={}", moduleInfo.mdppFirmwareTypeName());

            std::cout << fmt::format("{}\n", msg);
            ++moduleCount;
        }

        if (moduleCount)
            std::cout << fmt::format("Scan found {} modules in total.\n", moduleCount);
    }
    else
        std::cout << fmt::format("scanbus did not find any mesytec VME modules\n");

    return 0;
}

static const Command ScanbusCommand{
    .name = "scanbus",
    .description = "Scan the VME bus for mesytec VME modules",
    .help = unindent(R"~(
usage: mvlc-cli scanbus [--scan-begin=<addr>] [--scan-end=<addr>] [--probe-register=<addr>]
                        [--probe-amod=<amod>] [--probe-datawidth=<datawidth>]
                        [--stack-max-words=<numWords>]

    Scans the upper 16 bits of the VME address space for the presence of (mesytec) VME modules.
    Displays the hardware and firmware revisions of found modules and additionally the loaded
    firmware type for MDPP-like modules.

options:
    --scan-begin=<addr> (default=0x0000)
        16-bit start address for the scan.

    --scan-end=<addr> (default=0xffff)
        16-bit one-past-end address for the scan.

    --probe-register=<addr> (default=0)
        The 16-bit register address to read from.

    --probe-amod=<amod> (default=0x09)
        The VME amod to use when reading the probe register.

    --probe-datawidth=(d16|16|d32|32) (default=d16)
        VME datawidth to use when reading the probe register.

    --stack-max-words=<numWords> (default=255)
        Limit the size of the command stacks to execute to <numWords> words.
        Max is 2047 to use all of the stack memory.
)~"),
    .exec = scanbus_command,
};

DEF_EXEC_FUNC(mvlc_set_id_command)
{
    spdlog::trace("entered mvlc_set_id_command()");
    trace_log_parser_info(ctx.parser, "mvlc_set_id_command");

    unsigned ctrlId;

    if (!(ctx.parser(2) >> ctrlId))
    {
        std::cerr << "Error: invalid ctrlId given\n";
        return 1;
    }

    spdlog::trace("mvlc_set_id_command: ctrlId={}", ctrlId);

    auto [mvlc, ec] = make_and_connect_default_mvlc(ctx.parser);

    if (!mvlc || ec)
        return 1;

    if (auto ec = mvlc.writeRegister(registers::controller_id, ctrlId))
    {
        std::cerr << fmt::format("Error setting controller id: {}\n", ctrlId);
        return 1;
    }

    std::cout << fmt::format("MVLC controller id set to {}\n", ctrlId);

    return 0;
}

static const Command MvlcSetIdCommand{
    .name = "set_id",
    .description = "Set the MVLC controller id (aka crate id)",
    .help = unindent(
        R"~(usage: mvlc-cli set_id <ctrlId>

    Sets the MVLC controller id which is transmitted with every command response and in
    readout data frames.

)~"),
    .exec = mvlc_set_id_command,
};

DEF_EXEC_FUNC(register_read_command)
{
    spdlog::trace("entered register_read_command()");

    auto &parser = ctx.parser;
    trace_log_parser_info(parser, "register_read_command");

    u16 address = 0x0u;
    auto addressStr = parser[2];

    if (auto val = parse_unsigned<u16>(addressStr))
    {
        address = *val;
    }
    else
    {
        std::cerr << fmt::format("Error: invalid <address> value given: {}\n", addressStr);
        return 1;
    }

    spdlog::trace("register_read_command: address=0x{:04x}", address);

    auto [mvlc, ec] = make_and_connect_default_mvlc(parser);

    if (!mvlc || ec)
        return 1;

    u32 value = 0;

    if (auto ec = mvlc.readRegister(address, value))
    {
        std::cerr << fmt::format("Error from register read: {}\n", ec.message());
        return 1;
    }

    std::cout << fmt::format("register_read 0x{:04x} -> 0x{:08x} ({} decimal)\n", address, value,
                             value);

    return 0;
}

static const Command RegisterReadCommand{
    .name = "register_read",
    .description = "Read one of the internal MVLC registers",
    .help = R"~(
usage: mvlc-cli register_read <address>

    Read one of the internal MVLC registers.

options:
    <address>
        16-bit register address to read from.
)~",
    .exec = register_read_command,
};

DEF_EXEC_FUNC(register_write_command)
{
    spdlog::trace("entered register_write_command()");

    auto &parser = ctx.parser;
    trace_log_parser_info(parser, "register_write_command");

    u16 address = 0x0u;
    u32 value = 0x0u;

    auto addressStr = parser[2];
    auto valueStr = parser[3];

    if (auto val = parse_unsigned<u16>(addressStr))
    {
        address = *val;
    }
    else
    {
        std::cerr << fmt::format("Error: invalid <address> value given: {}\n", addressStr);
        return 1;
    }

    if (auto val = parse_unsigned<u32>(valueStr))
    {
        value = *val;
    }
    else
    {
        std::cerr << fmt::format("Error: invalid <value> given: {}\n", valueStr);
        return 1;
    }

    spdlog::trace("register_write_command: address=0x{:04x}, value=0x{:08x}", address, value);

    auto [mvlc, ec] = make_and_connect_default_mvlc(parser);

    if (!mvlc || ec)
        return 1;

    if (auto ec = mvlc.writeRegister(address, value))
    {
        std::cerr << fmt::format("Error from register write: {}\n", ec.message());
        return 1;
    }

    std::cout << fmt::format("register_write 0x{:04x} -> 0x{:08x} ({} decimal) ok\n", address,
                             value, value);

    return 0;
}

static const Command RegisterWriteCommand{
    .name = "register_write",
    .description = "Write one of the internal MVLC registers",
    .help = R"~(
usage: mvlc-cli register_write <address> <value>

    Write one of the internal MVLC registers.

options:
    <address>
        16-bit register address to write to.

    <value>
        16/32-bit register value to write.
)~",
    .exec = register_write_command,
};

DEF_EXEC_FUNC(vme_read_command)
{
    spdlog::trace("entered vme_read_command()");

    auto &parser = ctx.parser;
    parser.add_params({"--amod", "--datawidth", "--no-fifo", "--word-swap", "--max-transfers",
                       "--2esst-rate", "--repeat"});
    parser.parse(argv);
    trace_log_parser_info(parser, "vme_read_command");

    u8 amod = 0x09u;
    VMEDataWidth dataWidth = VMEDataWidth::D16;
    u32 address = 0x0u;
    bool fifo = true;
    u16 maxTransfers = 0xffffu;
    unsigned e2sstRate = 3;
    bool swapped = false;
    size_t repetitions = 1;

    std::string str; // tmp arg holder

    if (parser("--amod") >> str)
    {
        if (auto val = parse_unsigned<u8>(str))
        {
            amod = *val;
        }
        else
        {
            std::cerr << fmt::format("Error: invalid --amod value given: {}\n", str);
            return 1;
        }
    }

    if (parser("--datawidth") >> str)
    {
        if (auto dw = parse_vme_datawidth(str))
        {
            dataWidth = *dw;
        }
        else
        {
            std::cerr << fmt::format("Error: invalid --datawidth given: {}\n", str);
            return 1;
        }
    }

    if (parser("--repeat") >> str)
    {
        if (auto val = parse_unsigned<u32>(str))
        {
            repetitions = *val;
        }
        else
        {
            std::cerr << fmt::format("Error: invalid --repeat value given: {}\n", str);
            return 1;
        }
    }

    if (parser("--no-fifo"))
        fifo = false;

    if (parser("--word-swap"))
        swapped = true;

    if (parser("--max-transfers") >> str)
    {
        if (auto val = parse_unsigned<u16>(str))
        {
            maxTransfers = *val;
        }
        else
        {
            std::cerr << fmt::format("Error: invalid --max-transfers value given: {}\n", str);
            return 1;
        }
    }

    if (parser("--2esst-rate") >> str)
    {
        if (auto val = parse_unsigned<unsigned>(str))
        {
            if (*val > static_cast<unsigned>(Blk2eSSTRate::Rate320MB))
            {
                std::cerr << fmt::format(
                    "Error: invalid --2esst-rate value given: {} (out of range, supports 0-2)\n",
                    str);
                return 1;
            }
            e2sstRate = *val;
        }
        else
        {
            std::cerr << fmt::format("Error: invalid --2esst-rate value given: {}\n", str);
            return 1;
        }
    }

    auto addressStr = parser[2];

    if (auto val = parse_unsigned<u32>(addressStr))
    {
        address = *val;
    }
    else
    {
        std::cerr << fmt::format("Error: invalid <address> value given: {}\n", addressStr);
        return 1;
    }

    spdlog::trace("vme_read_command: amod=0x{:02x}, dataWidth={}, address=0x{:08x}, repetitions={}",
                  amod, dataWidth == VMEDataWidth::D16 ? "d16" : "d32", address, repetitions);

    auto [mvlc, ec] = make_and_connect_default_mvlc(parser);

    if (!mvlc || ec)
        return 1;

    u32 destValue = 0;
    std::vector<u32> destVector;

    for (size_t rep = 0; rep < repetitions; ++rep)
    {
        if (!vme_amods::is_block_mode(amod))
        {
            if (auto ec = mvlc.vmeRead(address, destValue, amod, dataWidth))
            {
                if (ec == MVLCErrorCode::StackSyntaxError)
                {
                    std::cerr << fmt::format("Error from VME read: {}. Check --amod value.\n",
                                             ec.message());
                }
                else
                {
                    std::cerr << fmt::format("Error from VME read: {}\n", ec.message());
                }
                return 1;
            }

            std::cout << fmt::format("vme_read 0x{:02x} {} 0x{:08x} -> 0x{:08x} ({} decimal)\n",
                                     amod, dataWidth == VMEDataWidth::D16 ? "d16" : "d32", address,
                                     destValue, destValue);
        }
        else
        {
            if (vme_amods::is_blt_mode(amod) || vme_amods::is_mblt_mode(amod))
            {
                if (!swapped)
                    ec = mvlc.vmeBlockRead(address, amod, maxTransfers, destVector, fifo);
                else
                    ec = mvlc.vmeBlockReadSwapped(address, amod, maxTransfers, destVector, fifo);
            }
            else if (vme_amods::is_2esst_mode(amod))
            {
                if (!swapped)
                    ec = mvlc.vmeBlockRead(address, static_cast<Blk2eSSTRate>(e2sstRate),
                                           maxTransfers, destVector, fifo);
                else
                    ec = mvlc.vmeBlockReadSwapped(address, static_cast<Blk2eSSTRate>(e2sstRate),
                                                  maxTransfers, destVector, fifo);
            }
            else
            {
                std::cerr << fmt::format("Error: unsupported block mode amod 0x{:02x}\n", amod);
                return 1;
            }

            if (ec == MVLCErrorCode::StackSyntaxError)
            {
                std::cerr << fmt::format("Error from VME block read: {}. Check --amod value.\n",
                                         ec.message());
                return 1;
            }
            else if (ec)
            {
                std::cerr << fmt::format("Error from VME block read: {}\n", ec.message());
                return 1;
            }

            std::cout << fmt::format(
                "vme_block_read --amod=0x{:02x} --datawidth={} --maxTransfers={} --fifo={}"
                " --swapped={} address=0x{:08x} -> {} words read\n",
                amod, dataWidth == VMEDataWidth::D16 ? "d16" : "d32", maxTransfers, fifo, swapped,
                address, destVector.size());

            std::cout << fmt::format("{:#010x}\n", fmt::join(destVector, "  \n"));
        }
    }

#if 0 // TODO: make a generic option to print these on exit
    auto counters = mvlc.getCmdPipeCounters();
    std::cout << fmt::format("cmd pipe counters 0: reads={}, bytes read={}, timeouts={}\n",
        counters.reads, counters.bytesRead, counters.timeouts);
    std::cout << fmt::format("cmd pipe counters 1: stackTxCount={}, stackExecRequestsLost={}, stackExecResponsesLost={}, stackTxRetries={}\n",
        counters.stackTransactionCount, counters.stackExecRequestsLost, counters.stackExecResponsesLost, counters.stackTransactionRetries);
#endif
    return 0;
}

static const Command VmeReadCommand{
    .name = "vme_read",
    .description = "Perform a single value vme read",
    .help = R"~(
usage: mvlc-cli vme_read [--amod=0x09] [--datawidth=16] <address>

    Perform a single value vme read.

options:
    --amod=<amod> (default=0x09)
        VME address modifier to send with the read command. Both non-block and block modes
        are supported. A list of address modifiers is available here: https://www.vita.com/page-1855176.

    [--datawidth=(d16|16|d32|32) (default=d16)]
        VME datawidth to use for the read. Required for non-block amods only.

    [--repeat=<num>(default=1)]
        Number of times to repeat the read command. Default is 1.

    [--no-fifo]
        Disable FIFO mode for block reads.

    [--word-swap]
        Enable word swapping for block reads.

    [--max-transfers=<num> (default=65535)]
        Maximum number of transfers to perform for block reads. Default is 65535.

    [--2esst-rate=<rate> (default=3)]
        For 2eSST block reads, specify the transfer rate. Valid values are:
            0: 160 MB/s
            1: 276 MB/s
            2: 320 MB/s

    <address>
        32-bit VME address to read from.

)~",
    .exec = vme_read_command,
};

DEF_EXEC_FUNC(vme_write_command)
{
    spdlog::trace("entered vme_write_command()");

    auto &parser = ctx.parser;
    parser.add_params({"--amod", "--datawidth", "--repeat"});
    parser.parse(argv);
    trace_log_parser_info(parser, "vme_write_command");

    u8 amod = 0x09u;
    VMEDataWidth dataWidth = VMEDataWidth::D16;
    u32 address = 0x0u;
    u32 value = 0x0u;
    std::string str;
    size_t repetitions = 1;

    if (parser("--amod") >> str)
    {
        if (auto val = parse_unsigned<u8>(str))
        {
            amod = *val;

            if (vme_amods::is_block_mode(amod))
            {
                std::cerr << fmt::format("Error: expected non-block vme amod value.\n");
                return 1;
            }
        }
        else
        {
            std::cerr << fmt::format("Error: invalid --amod value given: {}\n", str);
            return 1;
        }
    }

    if (parser("--datawidth") >> str)
    {
        if (auto dw = parse_vme_datawidth(str))
        {
            dataWidth = *dw;
        }
        else
        {
            std::cerr << fmt::format("Error: invalid --datawidth given: {}\n", str);
            return 1;
        }
    }

    if (parser("--repeat") >> str)
    {
        if (auto val = parse_unsigned<u32>(str))
        {
            repetitions = *val;
        }
        else
        {
            std::cerr << fmt::format("Error: invalid --repeat value given: {}\n", str);
            return 1;
        }
    }

    auto addressStr = parser[2];
    auto valueStr = parser[3];

    if (auto val = parse_unsigned<u32>(addressStr))
    {
        address = *val;
    }
    else
    {
        std::cerr << fmt::format("Error: invalid <address> value given: {}\n", addressStr);
        return 1;
    }

    if (auto val = parse_unsigned<u32>(valueStr))
    {
        value = *val;
    }
    else
    {
        std::cerr << fmt::format("Error: invalid <value> given: {}\n", addressStr);
        return 1;
    }

    spdlog::trace(
        "vme_write_command: amod=0x{:02x}, dataWidth={}, address=0x{:08x}, value=0x{:08x}", amod,
        dataWidth == VMEDataWidth::D16 ? "d16" : "d32", address, value);

    auto [mvlc, ec] = make_and_connect_default_mvlc(parser);

    if (!mvlc || ec)
        return 1;

    for (size_t rep = 0; rep < repetitions; ++rep)
    {
        if (auto ec = mvlc.vmeWrite(address, value, amod, dataWidth))
        {
            if (ec == MVLCErrorCode::StackSyntaxError)
            {
                std::cerr << fmt::format("Error from VME write: {}. Check --amod value.\n",
                                         ec.message());
            }
            else
            {
                std::cerr << fmt::format("Error from VME write: {}\n", ec.message());
            }
            return 1;
        }

        std::cout << fmt::format("vme_write 0x{:02x} {} 0x{:08x} 0x{:08x} ({} decimal) ok\n", amod,
                                 dataWidth == VMEDataWidth::D16 ? "d16" : "d32", address, value,
                                 value);
    }

    return 0;
}

static const Command VmeWriteCommand{
    .name = "vme_write",
    .description = "Perform a single value vme write",
    .help = R"~(
usage: mvlc-cli vme_write [--amod=0x09] [--datawidth=16] <address> <value>

    Perform a single value vme write.

options:
    --amod=<amod> (default=0x09)
        VME address modifier to send with the write command. Only non-block amods are allowed.
        A list of address modifiers is available here: https://www.vita.com/page-1855176.

    --datawidth=(d16|16|d32|32) (default=d16)
        VME datawidth to use for the write.

    <address>
        32 bit VME address to write to.

    <value>
        16/32 bit value to write.

    [--repeat=<num>(default=1)]
        Number of times to repeat the read command. Default is 1.
)~",
    .exec = vme_write_command,
};

namespace
{
struct RegisterMeta
{
    std::string name;
    std::string group;
    u16 address;
};

struct RegisterReadResult
{
    RegisterMeta meta;
    u32 value;
    std::string info;
};

using InfoDecoder = std::function<std::string(const std::vector<RegisterReadResult> &data)>;

std::string decode_ipv4(const std::vector<RegisterReadResult> &data)
{
    if (data.size() != 2)
        return "invalid data";

    u32 addr = (data[1].value << 16) | data[0].value;

    return fmt::format("{}.{}.{}.{}", (addr >> 24) & 0xff, (addr >> 16) & 0xff, (addr >> 8) & 0xff,
                       addr & 0xff);
}

std::string decode_mac(const std::vector<RegisterReadResult> &data)
{
    if (data.size() != 3)
        return "invalid data";

    return fmt::format("{:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}", (data[2].value >> 8) & 0xff,
                       data[2].value & 0xff, (data[1].value >> 8) & 0xff, data[1].value & 0xff,
                       (data[0].value >> 8) & 0xff, data[0].value & 0xff);
}

std::string decode_stack_exec_status(const std::vector<RegisterReadResult> &data)
{
    if (data.size() != 2)
        return "invalid data";

    auto frameFlags = extract_frame_flags(data[0].value);

    return fmt::format("FrameFlags={}, StackReference={:#010x}", format_frame_flags(frameFlags),
                       data[1].value);
}

static const std::vector<RegisterMeta> RegistersData = {
    {"daq_mode", {}, 0x1300},
    {"controller_id", {}, 0x1304},
    {"stack_exec_status0", "stack_exec_status", 0x1400},
    {"stack_exec_status1", "stack_exec_status", 0x1404},
    {"own_ip_lo", "own_ip", 0x4400},
    {"own_ip_hi", "own_ip", 0x4402},
    {"dhcp_ip_lo", "dhcp_ip", 0x4408},
    {"dhcp_ip_hi", "dhcp_ip", 0x440a},
    {"data_ip_lo", "data_dest_ip", 0x4410},
    {"data_ip_hi", "data_dest_ip", 0x4412},
    {"cmd_mac_0", "cmd_dest_mac", 0x4414},
    {"cmd_mac_1", "cmd_dest_mac", 0x4416},
    {"cmd_mac_2", "cmd_dest_mac", 0x4418},
    {"cmd_dest_port", {}, 0x441a},
    {"data_dest_port", {}, 0x441c},
    {"data_mac_0", "data_dest_mac", 0x441e},
    {"data_mac_1", "data_dest_mac", 0x4420},
    {"data_mac_2", "data_dest_mac", 0x4422},
    {"jumbo_frame_enable", {}, 0x4430},
    {"eth_delay_read", {}, 0x4432},
    {"hardware_id", {}, 0x6008},
    {"firmware_revision", {}, 0x600e},
    {"mcst_enable", {}, 0x6020},
    {"mcst_address", {}, 0x6024},
};

static const std::map<std::string, InfoDecoder> Decoders = {
    {"own_ip", decode_ipv4},       {"dhcp_ip", decode_ipv4},
    {"data_dest_ip", decode_ipv4}, {"cmd_dest_mac", decode_mac},
    {"data_dest_mac", decode_mac}, {"stack_exec_status", decode_stack_exec_status},
};
} // namespace

DEF_EXEC_FUNC(dump_registers_command)
{
    spdlog::trace("entered dump_registers_command()");

    auto &parser = ctx.parser;
    parser.add_params({"--yaml"});
    parser.parse(argv);
    trace_log_parser_info(parser, "dump_registers_command");

    auto [mvlc, ec] = make_and_connect_default_mvlc(parser);

    if (!mvlc || ec)
        return 1;

    std::vector<RegisterReadResult> registerValues;

    for (const auto &regMeta: RegistersData)
    {
        RegisterReadResult result{};
        result.meta = regMeta;

        if (result.meta.group.empty())
            result.meta.group = result.meta.name;

        if (auto ec = mvlc.readRegister(regMeta.address, result.value))
        {
            fmt::print("Error reading register '{}' ({:#06x}): {}\n", regMeta.name, regMeta.address,
                       ec.message());
            return 1;
        }

        registerValues.emplace_back(result);
    }

    std::map<std::string, std::vector<RegisterReadResult>> groupedValues;

    for (const auto &rv: registerValues)
    {
        groupedValues[rv.meta.group].emplace_back(rv);
    }

    // Populate RegisterReadResult.info with the return value from the decoder
    // function for each group.
    for (auto &[group, values]: groupedValues)
    {
        if (auto it = Decoders.find(group); it != Decoders.end())
        {
            auto decodedInfo = it->second(values);

            for (auto &rrr: values)
            {
                rrr.info = decodedInfo;
            }
        }
    }

    // Recreate the original flat table from the augmented grouped values.
    registerValues.clear();

    for (const auto &[_, values]: groupedValues)
    {
        for (const auto &rv: values)
        {
            registerValues.emplace_back(rv);
        }
    }

    if (!parser["--yaml"])
    {
        fmt::print("{:20s} {:20s} {:7s} {:10s}\n", "name", "group", "address", "value", "info");

        for (const auto &rv: registerValues)
        {
            fmt::print("{:20s} {:20s} {:#06x}  {:#010x} {}\n", rv.meta.name, rv.meta.group,
                       rv.meta.address, rv.value, rv.info);
        }
    }
    else
    {
        YAML::Emitter out;
        out << YAML::Hex;

        out << YAML::BeginSeq;

        for (const auto &rv: registerValues)
        {
            out << YAML::BeginMap;
            out << YAML::Key << "name" << YAML::Value << rv.meta.name;
            out << YAML::Key << "address" << YAML::Value << rv.meta.address;
            out << YAML::Key << "group" << YAML::Value << rv.meta.group;
            out << YAML::Key << "value" << YAML::Value << rv.value;
            out << YAML::Key << "info" << YAML::Value << rv.info;
            out << YAML::EndMap;
        }

        out << YAML::EndSeq;

        std::cout << out.c_str() << "\n";
    }

    return 0;
}

static const Command DumpRegistersCommand{
    .name = "dump_registers",
    .description = "Read and print internal MVLC registers",
    .help = R"~(
usage: mvlc-cli dump_registers [--yaml]

    Read and print internal MVLC registers. Use --yaml to get YAML formatted data
    instead of a human-readable table.
)~",
    .exec = dump_registers_command,
};

DEF_EXEC_FUNC(show_usb_devices)
{
    spdlog::trace("entered show_usb_devices()");
    trace_log_parser_info(ctx.parser, "show_usb_devices");

    auto listOptions = usb::ListOptions::MVLCDevices;

    if (ctx.parser["--all-devices"])
        listOptions = usb::ListOptions::AllDevices;

    const auto allDevices = usb::get_device_info_list(listOptions);

    for (const auto &devInfo: allDevices)
    {
        const char *speed = "unknown";

        if (devInfo.flags & usb::DeviceInfo::Flags::USB3)
            speed = "USB3";
        else if (devInfo.flags & usb::DeviceInfo::Flags::USB2)
            speed = "USB2";

        std::cout << fmt::format("index={}, serial='{}', description='{}', speed={}",
                                 devInfo.index, devInfo.serial, devInfo.description, speed);

        if (util::contains(devInfo.description, "MVLC"))
        {
            std::cout << fmt::format(", url='usb://{}'", devInfo.serial);
        }

        std::cout << "\n";
    }

    return 0;
}

static const Command ShowUsbDevicesCommand{
    .name = "show_usb_devices",
    .description = "List MVLC_USB devices present in the system",
    .help = R"~(
usage: mvlc-cli show_usb_devices [--all-devices]

    Print information about MVLC_USB devices connected to the system.

    If --all-devices is specified all devices found by the FTD3xx driver are
    listed.
)~",
    .exec = show_usb_devices,
};

// Note: This does not connect an MVLC instance as that class does way too much
// work for this use case and the InUse detection would get in our way. Instead
// the MVLC instance is created to get the remote host address and then a socket
// for sending data to the MVLC eth delay port is created and used.
DEF_EXEC_FUNC(send_eth_delay_command)
{
    spdlog::trace("entered send_eth_delay_command()");

    auto &parser = ctx.parser;
    trace_log_parser_info(parser, "send_eth_delay_command");

    auto delay = parse_unsigned<u16>(parser[2]);

    if (!delay)
    {
        std::cerr << "Error: invalid delay value given\n";
        return 1;
    }

    auto mvlc = make_mvlc_from_standard_params(parser);

    if (!mvlc)
        return 1;

    auto ethImpl = dynamic_cast<eth::Impl *>(mvlc.getImpl());

    if (!ethImpl)
    {
        std::cerr << "Error: send_eth_delay command requires an ETH connection\n";
        return 1;
    }

    std::error_code ec;
    auto remote = ethImpl->getRemoteAddress();
    int sock = eth::connect_udp_socket(remote, eth::DelayPort, &ec);

    if (ec || sock < 0)
    {
        std::cerr << fmt::format("Error: could not connect to remote address '{}': {}\n", remote,
                                 ec.message());
        return 1;
    }

    if (auto ec = eth::send_delay_command(sock, delay.value()))
    {
        std::cerr << fmt::format("Error: could not send EthDelay command: {}\n", ec.message());
        return 1;
    }

    std::cout << fmt::format("Sent EthDelay command to {} with delay {} µs\n", remote,
                             delay.value());
    return 0;
}

static const Command SendEthDelayCommand{
    .name = "send_eth_delay",
    .description = "Send an EthDelay command to the MVLC",
    .help = R"~(
usage: mvlc-cli [--mvlc <url/ip>] send_eth_delay <delay_µs>

    Send an EthDelay command to the MVLC with the given delay in microseconds.
    Delay is a 16-bit value, max is 65535 µs.
)~",
    .exec = send_eth_delay_command,
};

// Sends a single register read to the ETH command port and returns true if any
// answer arrives within timeout_ms. Cheap compared to MVLC::connect() which
// retries for several seconds if the MVLC is offline.
bool probe_mvlc_eth(const std::string &host, unsigned timeout_ms)
{
    int sock = eth::connect_udp_socket(host, eth::CommandPort);

    if (sock < 0)
        return false;

    eth::set_socket_read_timeout(sock, timeout_ms);

    auto request = make_command_buffer(
        SuperCommandBuilder().addReferenceWord(0x1337u).addReadLocal(registers::hardware_id));

    std::array<u8, eth::JumboFrameMaxSize> response;
    size_t bytesTransferred = 0;
    bool alive = false;

    if (!eth::write_to_socket(sock, reinterpret_cast<const u8 *>(request.data()),
                              request.size() * sizeof(u32), bytesTransferred))
    {
        alive = !eth::receive_one_packet(sock, response.data(), response.size(), bytesTransferred,
                                         timeout_ms) &&
                bytesTransferred > 0;
    }

    eth::close_socket(sock);
    return alive;
}

bool probe_mvlc_usb(const std::string &serial)
{
    auto devices = usb::get_device_info_list(usb::ListOptions::MVLCDevices);
    return std::any_of(std::begin(devices), std::end(devices),
                       [&serial](const auto &dev) { return dev.serial == serial; });
}

// Returns the status byte of the NOP response on success.
std::optional<u8> enable_and_check_mvp_flash_interface(MVLC &mvlc, u32 base,
                                                       const std::string &deviceInfo)
{
    if (auto ec = mvp::enable_flash_interface(mvlc, base))
    {
        std::cerr << fmt::format("Error enabling the MVP flash interface: {}\n", ec.message());
        return {};
    }

    u8 statusByte = 0;
    auto ec = mvp::clear_output_fifo(mvlc, base);

    if (!ec)
        ec = mvp::nop(mvlc, base, &statusByte);

    if (ec)
    {
        std::cerr << fmt::format(
            "Error: no valid MVP response from {} ({}). The device probably does not support MVP.\n",
            deviceInfo, ec.message());
        mvp::disable_flash_interface(mvlc, base);
        return {};
    }

    return statusByte;
}

// Uses the dipswitch setting from the MVP status byte if no area was given.
std::pair<u8, std::string> select_boot_area(std::optional<u8> area, u8 statusByte)
{
    if (area)
        return { *area, fmt::format("area={}", *area) };

    auto dips = mvp::dipswitch_from_status(statusByte);
    return { dips, fmt::format("area={} from dipswitch", dips) };
}

std::string module_info_string(const scanbus::VMEModuleInfo &info)
{
    auto typeName = info.moduleTypeName();
    auto result = fmt::format("{} at {:#010x}, hwId={:#06x}, fwId={:#06x}",
                              typeName.empty() ? "unknown module" : typeName, info.address,
                              info.hwId, info.fwId);

    if (vme_modules::is_mdpp(info.hwId))
        result += fmt::format(", mdpp_fw_type={}", info.mdppFirmwareTypeName());

    return result;
}

// Reboots a mesytec VME module through its MVP flash interface, then polls the
// module via VME until it went offline and responds again.
int reboot_module(MVLC &mvlc, u32 base, std::optional<u8> areaArg, unsigned timeout_s, bool wait)
{
    scanbus::VMEModuleInfo info{};

    if (auto ec = scanbus::read_module_info(mvlc, base, info))
    {
        std::cerr << fmt::format("Error: could not read module info from {:#010x}: {}\n", base,
                                 ec.message());
        return 1;
    }

    auto statusByte = enable_and_check_mvp_flash_interface(mvlc, base, module_info_string(info));

    if (!statusByte)
        return 1;

    const auto [area, areaInfo] = select_boot_area(areaArg, *statusByte);

    // The module may reboot before acknowledging the last byte of the boot
    // instruction, so a missing VME response is accepted for that write.
    const std::vector<u8> instr = { mvp::opcodes::BFP, mvp::AccessCode[0], mvp::AccessCode[1] };

    auto ec = mvp::write_instruction(mvlc, base, instr);

    if (!ec)
    {
        ec = mvlc.vmeWrite(base + mvp::InputFifoRegister, area, vme_amods::A32,
                           VMEDataWidth::D16);

        if (ec == MVLCErrorCode::NoVMEResponse)
        {
            spdlog::debug("reboot_module: no VME response to the last boot instruction byte");
            ec = {};
        }
    }

    if (ec)
    {
        std::cerr << fmt::format("Error sending the boot instruction: {}\n", ec.message());
        return 1;
    }

    std::cout << fmt::format("Sent boot command to {} ({})\n", module_info_string(info), areaInfo);

    if (!wait)
        return 0;

    using Clock = std::chrono::steady_clock;
    const auto PollInterval = std::chrono::milliseconds(250);
    const auto tStart = Clock::now();
    const auto deadline = tStart + std::chrono::seconds(timeout_s);
    bool seenOffline = false;
    bool backOnline = false;
    scanbus::VMEModuleInfo newInfo{};

    while (Clock::now() < deadline)
    {
        auto tPoll = Clock::now();
        auto readEc = scanbus::read_module_info(mvlc, base, newInfo);

        spdlog::debug("reboot_module: poll {:#010x}: {}", base,
                      readEc ? readEc.message() : module_info_string(newInfo));

        if (readEc)
        {
            if (readEc != MVLCErrorCode::NoVMEResponse && readEc != MVLCErrorCode::VMEBusError)
            {
                std::cerr << fmt::format("Error polling module {:#010x}: {}\n", base,
                                         readEc.message());
                return 1;
            }

            seenOffline = true;
        }
        else if (seenOffline)
        {
            backOnline = true;
            break;
        }

        std::this_thread::sleep_until(tPoll + PollInterval);
    }

    if (!seenOffline)
    {
        std::cerr << fmt::format(
            "Error: module {:#010x} did not go offline within {} s, the reboot probably failed.\n",
            base, timeout_s);
        return 1;
    }

    if (!backOnline)
    {
        std::cerr << fmt::format(
            "Error: module {:#010x} did not come back within {} s. Use --timeout to wait longer.\n",
            base, timeout_s);
        return 1;
    }

    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - tStart);

    std::cout << fmt::format("{} back online after {:.1f} s\n", module_info_string(newInfo),
                             elapsed.count() / 1000.0);

    return 0;
}

DEF_EXEC_FUNC(reboot_command)
{
    spdlog::trace("entered reboot_command()");

    auto &parser = ctx.parser;
    parser.add_params({"--area", "--timeout"});
    parser.parse(argv);
    trace_log_parser_info(parser, "reboot_command");

    std::optional<u8> areaArg;
    unsigned timeout_s = 10;
    std::string str;

    if (parser("--area") >> str)
    {
        auto val = parse_unsigned<u8>(str);

        if (!val || *val > mvp::AreaMax)
        {
            std::cerr << fmt::format("Error: invalid --area value given: {}\n", str);
            return 1;
        }

        areaArg = *val;
    }

    if (parser("--timeout") >> str)
    {
        auto val = parse_unsigned<unsigned>(str);

        if (!val)
        {
            std::cerr << fmt::format("Error: invalid --timeout value given: {}\n", str);
            return 1;
        }

        timeout_s = *val;
    }

    u32 base = SelfVMEAddress;

    if (auto addressStr = parser[2]; !addressStr.empty())
    {
        auto val = parse_unsigned<u32>(addressStr);

        if (!val || (*val & 0xffffu))
        {
            std::cerr << fmt::format(
                "Error: invalid <vme-address> given: {} (low 16 bits must be zero)\n", addressStr);
            return 1;
        }

        base = *val;
    }

    auto [mvlc, ec] = make_and_connect_default_mvlc(parser);

    if (!mvlc || ec)
        return 1;

    if (base != SelfVMEAddress)
        return reboot_module(mvlc, base, areaArg, timeout_s, !parser["--no-wait"]);

    if (mvlc.firmwareRevision() < mvp::MVLCMinFirmwareRevision)
    {
        std::cerr << fmt::format(
            "Error: rebooting through VME requires MVLC firmware >= FW{:04x}, found FW{:04x}."
            " Power cycle the crate instead.\n",
            mvp::MVLCMinFirmwareRevision, mvlc.firmwareRevision());
        return 1;
    }

    // The MVLC re-enumerates on USB and may get a new FTDI index. The serial
    // stays the same.
    std::function<bool ()> probe;
    std::function<MVLC ()> makeMvlc;

    if (auto usbImpl = dynamic_cast<usb::Impl *>(mvlc.getImpl()))
    {
        auto serial = usbImpl->getDeviceInfo().serial;
        probe = [serial] { return probe_mvlc_usb(serial); };
        makeMvlc = [serial] { return make_mvlc_usb(serial); };
    }
    else if (auto ethImpl = dynamic_cast<eth::Impl *>(mvlc.getImpl()))
    {
        auto host = ethImpl->getHost();
        probe = [host] { return probe_mvlc_eth(host, 200); };
        makeMvlc = [host] { return make_mvlc_eth(host); };
    }
    else
    {
        std::cerr << "Error: unsupported MVLC connection type\n";
        return 1;
    }

    const auto connectionInfo = mvlc.connectionInfo();

    auto statusByte =
        enable_and_check_mvp_flash_interface(mvlc, base, fmt::format("MVLC {}", connectionInfo));

    if (!statusByte)
        return 1;

    const auto [area, areaInfo] = select_boot_area(areaArg, *statusByte);

    // The USB read thread warns about the vanishing device during the reboot.
    // Silence it unless a more verbose log level was requested.
    auto usbLogger = get_logger("mvlc_usb");
    const auto usbLogLevel = usbLogger->level();
    std::shared_ptr<void> restoreUsbLogLevel(nullptr, [&](void *)
                                             { usbLogger->set_level(usbLogLevel); });

    if (usbLogLevel == spdlog::level::warn)
        usbLogger->set_level(spdlog::level::err);

    if (auto ec = mvp::send_boot_instruction(mvlc, base, area))
    {
        std::cerr << fmt::format("Error sending the boot instruction: {}\n", ec.message());
        return 1;
    }

    mvlc.disconnect();

    std::cout << fmt::format("Sent boot command to MVLC {} ({})\n", connectionInfo, areaInfo);

    if (parser["--no-wait"])
        return 0;

    using Clock = std::chrono::steady_clock;
    const auto PollInterval = std::chrono::milliseconds(250);
    const auto tStart = Clock::now();
    const auto deadline = tStart + std::chrono::seconds(timeout_s);
    bool seenOffline = false;
    bool backOnline = false;

    while (Clock::now() < deadline)
    {
        auto tPoll = Clock::now();
        bool online = probe();

        if (!online)
            seenOffline = true;
        else if (seenOffline)
        {
            backOnline = true;
            break;
        }

        std::this_thread::sleep_until(tPoll + PollInterval);
    }

    if (!seenOffline)
    {
        std::cerr << fmt::format(
            "Error: MVLC did not go offline within {} s, the reboot probably failed.\n", timeout_s);
        return 1;
    }

    MVLC newMvlc;
    std::error_code connectEc = make_error_code(MVLCErrorCode::IsDisconnected);

    while (backOnline && Clock::now() < deadline)
    {
        newMvlc = makeMvlc();

        if (!(connectEc = newMvlc.connect()))
            break;

        std::this_thread::sleep_for(PollInterval);
    }

    if (connectEc)
    {
        std::cerr << fmt::format(
            "Error: MVLC did not come back within {} s (last connect error: {})."
            " Use --timeout to wait longer.\n",
            timeout_s, connectEc.message());
        return 1;
    }

    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - tStart);

    std::cout << fmt::format("MVLC {} back online after {:.1f} s, hardwareId={:#06x}, firmware=FW{:04x}\n",
                             newMvlc.connectionInfo(), elapsed.count() / 1000.0,
                             newMvlc.hardwareId(), newMvlc.firmwareRevision());

    return 0;
}

static const Command RebootCommand{
    .name = "reboot",
    .description = "Reboot the MVLC or a mesytec VME module into the given flash area",
    .help = unindent(
        R"~(usage: mvlc-cli reboot [--area=<area>] [--timeout=<seconds>] [--no-wait] [<vme-address>=0xffff0000]

    Reboots the MVLC or a mesytec VME module through its VME <-> MVP flash
    interface. <vme-address> defaults to 0xffff0000, the MVLC itself.

    MVLC: requires MVLC firmware FW0036 or later. After sending the boot command
    mvlc-cli waits for the MVLC to go offline and come back, then reconnects and
    prints the firmware revision. USB connections are reopened by serial number,
    ETH connections by hostname/IP. With DHCP the MVLC may come back with a
    different IP address.

    Module: the module at <vme-address> must support MVP access through VME. The
    MVLC stays connected and polls the module until it stops responding and
    comes back, then prints the module type and firmware revision.

    Example: mvlc-cli reboot 0x01000000

options:
    --area=<area>
        Flash area to boot into. Range [0, 3]. Defaults to the area selected by
        the device's dipswitch, i.e. the area booted at power-up. The currently
        running area cannot be read through MVP.

    --timeout=<seconds> (default=10)
        Max time to wait for the device to reboot and respond again.

    --no-wait
        Exit right after sending the boot command.
)~"),
    .exec = reboot_command,
};

int main(int argc, char *argv[])
{
    std::string generalHelp = R"~(
usage: mvlc-cli [-v | --version] [-h | --help [-a]]
                [--log-level=(off|error|warn|info|debug|trace)]
                [--trace] [--debug] [--info] [--show-log-timestamps]
                [--mvlc <url> | --mvlc-usb | --mvlc-usb-index <index> |
                 --mvlc-usb-serial <serial> | --mvlc-eth <hostname>
                 --mvlc-force-connect] [--always-check-stack-exec-status]
                [--mvlc-keep-packet-allowance]
                <command> [<args>]

Core Commands:
    help <command>
        Show help for the given command and exit.

    list-commands | help -a
        Print list of available commands.

Core Switches:
    -v | --version
        Show mvlc-cli and mesytec-mvlc versions and exit.

    -h <command> | --help <command>
        Show help for the given command and exit.

    -h -a | --help -a
        Same as list-commands: print a list of available commands.

MVLC connection URIs:
    mvlc-cli supports the following URI schemes with --mvlc <uri> to connect to MVLCs:
        usb://                   Use the first USB device
        usb://<serial-string>    USB device matching the given serial number
        usb://@<index>           USB device with the given logical FTDI driver index
        eth://<hostname|ip>      ETH/UDP with a hostname or an ip-address
        udp://<hostname|ip>      ETH/UDP with a hostname or an ip-address
        hostname                 No scheme part -> interpreted as a hostname for ETH/UDP

    Alternatively the transport specific options --mvlc-usb, --mvlc-usb-index,
    --mvlc-usb-serial and --mvlc-eth may be used.

    If none of the above is given MVLC_ADDRESS from the environment is used as
    the MVLC URI.

    Use --mvlc-force-connect to forcibly disable DAQ mode when connecting. Use
    this when you get the "MVLC is in use" error on connect.

    If --always-check-stack-exec-status is given the library will read and
    evaluate the two stack_exec_status registers after every MVLC stack
    transaction. Use this to ensure correct behavior of the firmware.

    By default the UDP packet allowance (register 0x4504) is disabled on connect.
    Use --mvlc-keep-packet-allowance to leave it unchanged, e.g. when setting it
    up using multiple mvlc-cli invocations.
)~";

    spdlog::set_level(spdlog::level::warn);
    mesytec::mvlc::set_global_log_level(spdlog::level::warn);

    if (argc < 2)
    {
        std::cout << generalHelp;
        return 1;
    }

    argh::parser parser({"-h", "--help", "--log-level"});
    add_mvlc_standard_params(parser);
    parser.parse(argv);

    {
        std::string logLevelName;
        if (parser("--log-level") >> logLevelName)
            logLevelName = str_tolower(logLevelName);
        else if (parser["--trace"])
            logLevelName = "trace";
        else if (parser["--debug"])
            logLevelName = "debug";
        else if (parser["--info"])
            logLevelName = "info";

        if (!logLevelName.empty())
        {
            const auto level = spdlog::level::from_str(logLevelName);
            spdlog::set_level(level);
            mesytec::mvlc::set_global_log_level(level);
        }

        if (parser["--show-log-timestamps"])
            mesytec::mvlc::set_log_pattern("[%Y-%m-%d %H:%M:%S.%e] [%^%l%$] %v");
        else
            mesytec::mvlc::set_log_pattern("[%^%l%$] %v");
    }

    trace_log_parser_info(parser, "mvlc-cli");

    CliContext ctx;
    ctx.generalHelp = generalHelp;

    ctx.commands.insert(HelpCommand);
    ctx.commands.insert(ListCmdsCommand);
    ctx.commands.insert(MvlcVersionCommand);
    ctx.commands.insert(MvlcStackInfoCommand);
    ctx.commands.insert(ScanbusCommand);
    ctx.commands.insert(MvlcSetIdCommand);
    ctx.commands.insert(RegisterReadCommand);
    ctx.commands.insert(RegisterWriteCommand);
    ctx.commands.insert(RebootCommand);
    ctx.commands.insert(VmeReadCommand);
    ctx.commands.insert(VmeWriteCommand);
    ctx.commands.insert(DumpRegistersCommand);
    ctx.commands.insert(ShowUsbDevicesCommand);
    ctx.commands.insert(SendEthDelayCommand);
    ctx.parser = parser;

    // mvlc-cli                 // show generalHelp
    // mvlc-cli -h              // show generalHelp
    // mvlc-cli -h -a           // call list-commands
    // mvlc-cli -h vme_read     // find cmd by name and output its help
    // mvlc-cli vme_read -h     // same as above
    // mvlc-cli help vme_read   // call 'help', let it parse 'vme_read'

    {
        std::string cmdName;
        if ((parser({"-h", "--help"}) >> cmdName))
        {
            if (auto cmd = ctx.commands.find(Command{cmdName}); cmd != ctx.commands.end())
            {
                std::cout << cmd->help;
                return 0;
            }

            std::cerr << fmt::format("Error: no such command '{}'\n"
                                     "Use 'mvlc-cli list-commands' to get a list of commands\n",
                                     cmdName);
            return 1;
        }
    }

    if (auto cmdName = parser[1]; !cmdName.empty())
    {
        if (auto cmd = ctx.commands.find(Command{parser[1]}); cmd != ctx.commands.end())
        {
            spdlog::trace("parsed cli: found cmd='{}'", cmd->name);
            if (parser[{"-h", "--help"}])
            {
                spdlog::trace(
                    "parsed cli: found -h flag for command {}, directly displaying help text",
                    cmd->name);
                std::cout << cmd->help;
                return 0;
            }

            spdlog::trace("parsed cli: executing cmd='{}'", cmd->name);
            return cmd->exec(ctx, *cmd, argc, const_cast<const char **>(argv));
        }
        else
        {
            std::cerr << fmt::format("Error: no such command '{}'\n", parser[1]);
            return 1;
        }
    }

    assert(parser[1].empty());

    if (parser[{"-h", "--help"}])
    {
        if (parser["-a"])
            return ListCmdsCommand.exec(ctx, ListCmdsCommand, argc,
                                        const_cast<const char **>(argv));
        std::cout << generalHelp << "\n";
        print_command_list(std::cout, ctx.commands);
        return 0;
    }

    if (parser[{"-v", "--version"}])
    {
        std::cout << fmt::format("mvlc-cli - version {}\n", mesytec::mvlc::library_version());
        return 0;
    }

    spdlog::warn("no command given");
    std::cout << generalHelp;
    return 1;
}
