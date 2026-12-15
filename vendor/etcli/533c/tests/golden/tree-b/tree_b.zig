const std = @import("std");
const cli = @import("cli");

pub const root = cli.Cmd{
    .name = "tool",
    .desc = "Tree B: hidden, deprecated, inherited and escaped",
    .flags = &.{
        .{ .long = "--global", .short = 'g', .kind = .bool, .desc = "Global flag" },
        .{ .long = "--quiet", .kind = .bool, .hidden = true, .desc = "Hidden flag" },
        .{ .long = "--old", .kind = .bool, .deprecated = .{ .message = "Replaced.", .replacement = "--new" }, .desc = "Legacy flag" },
        .{ .long = "--level", .short = 'l', .kind = .int, .env = "TOOL_LEVEL", .desc = "Verbosity level" },
        .{ .long = "--out", .kind = .string, .value_name = "FILE", .desc = "Write to C:\\tmp \"quoted\"\tand tabbed" },
        .{ .long = "--workdir", .kind = .path, .completion = cli.Completion.directories, .default = .{ .string = "." }, .desc = "Working directory" },
    },
    .flag_groups = &.{
        .{ .name = "level-or-out", .mode = .mutually_exclusive, .flags = &.{ "--level", "--out" } },
    },
    .doc = .{
        .notes = &.{ ".Starts with a dot", "'Starts with a tick and a \\ backslash" },
        .files = &.{ "/etc/tool.conf", "~/.toolrc" },
        .bugs = &.{"Report at the tracker."},
        .authors = &.{ "A. Author", "B. Author" },
        .homepage = "https://example.test/b",
        .license = "MIT",
        .copyright = "Copyright 2026",
        .version = "1.2.3",
        .source_url = "https://example.test/b/src",
    },
    .cmds = &.{
        .{
            .name = "group",
            .aliases = &.{ "g", "grp" },
            .desc = "Parent command",
            .long_desc = "Longer prose about the parent.",
            .flags = &.{
                .{ .long = "--profile", .kind = .string, .desc = "Profile name" },
                .{ .long = "--secret", .kind = .string, .hidden = true, .desc = "Hidden here" },
            },
            .cmds = &.{
                .{
                    .name = "run",
                    .desc = "Leaf command",
                    .flags = &.{
                        .{ .long = "--count", .short = 'c', .kind = .int, .default = .{ .int = -3 }, .desc = "Run count" },
                        .{ .long = "--wait", .kind = .duration, .default = .{ .duration = 90 * 1_000_000_000 }, .desc = "Wait" },
                        .{ .long = "--mode", .kind = .string, .completion = cli.Completion.valueChoices(&.{ "fast", "slow" }), .desc = "Mode" },
                    },
                    .flag_groups = &.{
                        .{ .name = "leaf-scope", .mode = .required_exactly_one, .flags = &.{ "--wait", "--count" } },
                    },
                    .positionals = &.{
                        .{ .name = "target", .desc = "Target id", .kind = .string, .completion = cli.Completion.valueChoices(&.{ "alpha", "beta" }) },
                    },
                    .doc = .{
                        .examples = &.{
                            .{ .title = "Basic", .command = "tool group run alpha", .desc = "Runs alpha." },
                            .{ .command = "tool group run beta" },
                        },
                        .exit_codes = &.{ .{ .code = 0, .desc = "Success." }, .{ .code = 2, .desc = "Usage error." } },
                    },
                },
            },
        },
        .{ .name = "secret", .hidden = true, .desc = "Hidden command", .flags = &.{.{ .long = "--x", .kind = .bool, .desc = "x" }} },
        .{ .name = "legacy", .deprecated = .{ .message = "Gone soon.", .replacement = "group" }, .desc = "Old command" },
    },
};

const Out = struct { path: []const u8, data: []const u8 };

pub fn main(init: std.process.Init) !void {
    const io = init.io;
    const dir = std.Io.Dir.cwd();
    const outs = comptime [_]Out{
        .{ .path = "out/tool.bash", .data = cli.completion.script(root, .bash) },
        .{ .path = "out/_tool", .data = cli.completion.script(root, .zsh) },
        .{ .path = "out/tool.fish", .data = cli.completion.script(root, .fish) },
        .{ .path = "out/tool.1", .data = cli.man.page(root, &.{}, .{}) },
        .{ .path = "out/tool-group.1", .data = cli.man.page(root, &.{"group"}, .{}) },
        .{ .path = "out/tool-group-run.1", .data = cli.man.page(root, &.{ "group", "run" }, .{}) },
        .{ .path = "out/tool.schema.json", .data = cli.schema.json(root, .{}) },
        .{ .path = "out/tool.schema.tree.json", .data = cli.schema.json(root, .{ .include_command_tree = true }) },
        .{ .path = "out/hidden.tool.bash", .data = cli.completion.scriptWithOptions(root, .bash, .{ .include_hidden = true }) },
        .{ .path = "out/hidden._tool", .data = cli.completion.scriptWithOptions(root, .zsh, .{ .include_hidden = true }) },
        .{ .path = "out/hidden.tool.fish", .data = cli.completion.scriptWithOptions(root, .fish, .{ .include_hidden = true }) },
        .{ .path = "out/nodeprecated.tool.bash", .data = cli.completion.scriptWithOptions(root, .bash, .{ .include_deprecated = false }) },
        .{ .path = "out/nodeprecated.tool.fish", .data = cli.completion.scriptWithOptions(root, .fish, .{ .include_deprecated = false }) },
        .{ .path = "out/hidden.tool.1", .data = cli.man.page(root, &.{}, .{ .include_hidden = true }) },
        .{ .path = "out/titled.tool.8", .data = cli.man.page(root, &.{}, .{ .section = 8, .title = "My \"Tool\"", .date = "2026-12-15", .source = "tool 1.2.3", .manual = "Admin Manual", .include_inherited_flags = false }) },
        .{ .path = "out/hidden.tool.schema.json", .data = cli.schema.json(root, .{ .include_hidden = true }) },
        .{ .path = "out/lean.tool.schema.json", .data = cli.schema.json(root, .{ .include_docs = false, .include_env_metadata = false, .include_inherited_flags = false, .include_deprecated = false }) },
    };
    try dir.createDirPath(io, "out");
    inline for (outs) |o| try dir.writeFile(io, .{ .sub_path = o.path, .data = o.data });
}
