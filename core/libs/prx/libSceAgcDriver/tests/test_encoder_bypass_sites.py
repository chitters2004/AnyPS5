import re
import sys
import unittest
from bisect import bisect_right
from pathlib import Path

DRIVER = Path(__file__).resolve().parents[1]

LOOKUP = re.compile(r'Function\s*<\s*PFN_vkCmd\w+\s*>\s*\(\s*"(vkCmd\w+)"\s*\)(\s*\()?')
DEVICE_PROC = re.compile(r'deviceProc\s*\([^;]*?"(vkCmd\w+)"')
OPAQUE = re.compile(r'//[^\n]*|/\*.*?\*/|R"([^()\\\s]*)\(.*?\)\1"|"(?:\\.|[^"\\\n])*"|(?<![0-9A-Fa-f])\'(?:\\.|[^\'\\\n])+\'', re.S)
CONTROL = {"if", "for", "while", "switch", "catch", "return", "alignas", "decltype", "noexcept", "requires"}


DEVICE_TABLE = "fills the device table, whose vkCmd entries the command encoder then replaces"
RECORDER_MEMBER = "a recorder member, replaced by the encoder's table entry where it has one; every other use takes the batch through BatchCommands::Use::Quiesced"
CHECKPOINT = "a checkpoint marker written into live(), which settles the encoder first"
PRESENTATION = "records into the presentation's own command buffer, which the encoder never records"
HEADSET = "records into the headset's own command buffer, which the encoder never records"
DEVICE_CHECKPOINT = "a dispatch's checkpoint marker, written into the open batch once the encoder has settled: before the dispatch by BeforeCommandLookup, after it by the dispatch's own table call"
SETTLED = "a lookup that settles the encoder, followed by straight-line calls with no encoding window in between"

AUDITED = {
    "Execution/src/PresentationPass.cpp": {
        ("PresentationPass::BindTexels", "vkCmdPipelineBarrier"): PRESENTATION,
    },
    "Execution/src/PresentationScaler.cpp": {
        ("PresentationScaler::RecordUpload", "vkCmdPipelineBarrier"): PRESENTATION,
        ("PresentationScaler::RecordClear", "vkCmdPipelineBarrier"): PRESENTATION,
        ("PresentationScaler::RecordBlitInto", "vkCmdPipelineBarrier"): PRESENTATION,
        ("PresentationScaler::RecordLetterbox", "vkCmdPipelineBarrier"): PRESENTATION,
    },
    "Execution/src/VulkanDevice.cpp": {
        ("CreateMarkerBuffer", "vkCmdWriteBufferMarkerAMD"): DEVICE_CHECKPOINT,
        ("VulkanDevice::VulkanDevice", "vkCmdSetCheckpointNV"): DEVICE_CHECKPOINT,
        ("VulkanDevice::HmdBlit", "vkCmdPipelineBarrier"): HEADSET,
        ("VulkanDevice::HmdBlit", "vkCmdBlitImage"): HEADSET,
        ("VulkanDevice::present", "vkCmdPipelineBarrier"): PRESENTATION,
    },
    "Graphics/src/DepthSurface.cpp": {
        ("DepthToStoragePass", "vkCmdPushDescriptorSetKHR"): "the cached pointer DepthToStoragePass::Record calls, which runs with no encoding window on its path",
        ("Copy", "vkCmdCopyImageToBuffer"): SETTLED,
        ("Copy", "vkCmdCopyBufferToImage"): SETTLED,
    },
    "Graphics/src/Draw.cpp": {
        ("captureInputs", "vkCmdCopyBuffer"): SETTLED,
    },
    "Graphics/src/GpuColorTransfer.cpp": {
        ("GpuColorTransfer::dispatch", "vkCmdPipelineBarrier"): SETTLED,
    },
    "Graphics/src/PlaceholderImages.cpp": {
        ("PlaceholderImages::PlaceholderImages", "vkCmdPipelineBarrier"): SETTLED,
    },
    "Graphics/src/Recorder.cpp": {
        ("PrepareCheckpointMarker", "vkCmdWriteBufferMarkerAMD"): CHECKPOINT,
        ("WriteNvCheckpointToken", "vkCmdSetCheckpointNV"): CHECKPOINT,
        ("Recorder::Recorder", "vkCmdUpdateBuffer"): RECORDER_MEMBER,
        ("Recorder::Recorder", "vkCmdPipelineBarrier"): RECORDER_MEMBER,
        ("Recorder::Recorder", "vkCmdBeginQuery"): RECORDER_MEMBER,
        ("Recorder::Recorder", "vkCmdEndQuery"): RECORDER_MEMBER,
        ("Recorder::Recorder", "vkCmdResetQueryPool"): RECORDER_MEMBER,
        ("Recorder::Recorder", "vkCmdCopyQueryPoolResults"): RECORDER_MEMBER,
        ("Recorder::Recorder", "vkCmdPushConstants"): RECORDER_MEMBER,
        ("Recorder::Recorder", "vkCmdDispatch"): RECORDER_MEMBER,
        ("Recorder::timingCommands", "vkCmdWriteTimestamp"): "the timing stamp, which timingCommands returns with live() when its window does not encode",
    },
    "Graphics/src/Resources.cpp": {
        ("FillDeviceFunctions", "vkCmdPipelineBarrier"): DEVICE_TABLE,
        ("FillDeviceFunctions", "vkCmdCopyBuffer"): DEVICE_TABLE,
        ("FillDeviceFunctions", "vkCmdUpdateBuffer"): DEVICE_TABLE,
        ("FillDeviceFunctions", "vkCmdFillBuffer"): DEVICE_TABLE,
        ("FillDeviceFunctions", "vkCmdBindDescriptorSets"): DEVICE_TABLE,
        ("FillDeviceFunctions", "vkCmdPushConstants"): DEVICE_TABLE,
        ("FillDeviceFunctions", "vkCmdDispatch"): DEVICE_TABLE,
        ("FillDeviceFunctions", "vkCmdDispatchIndirect"): DEVICE_TABLE,
        ("FillDeviceFunctions", "vkCmdDispatchBase"): DEVICE_TABLE,
        ("FillDeviceFunctions", "vkCmdBeginRenderPass"): DEVICE_TABLE,
        ("FillDeviceFunctions", "vkCmdEndRenderPass"): DEVICE_TABLE,
        ("FillDeviceFunctions", "vkCmdBeginRenderingKHR"): DEVICE_TABLE,
        ("FillDeviceFunctions", "vkCmdEndRenderingKHR"): DEVICE_TABLE,
        ("FillDeviceFunctions", "vkCmdBindVertexBuffers"): DEVICE_TABLE,
        ("FillDeviceFunctions", "vkCmdBindIndexBuffer"): DEVICE_TABLE,
        ("FillDeviceFunctions", "vkCmdDraw"): DEVICE_TABLE,
        ("FillDeviceFunctions", "vkCmdDrawIndexed"): DEVICE_TABLE,
        ("FillDeviceFunctions", "vkCmdDrawIndirect"): DEVICE_TABLE,
        ("FillDeviceFunctions", "vkCmdDrawIndexedIndirect"): DEVICE_TABLE,
        ("FillDeviceFunctions", "vkCmdCopyBufferToImage"): DEVICE_TABLE,
        ("FillDeviceFunctions", "vkCmdCopyImageToBuffer"): DEVICE_TABLE,
        ("FillDeviceFunctions", "vkCmdClearColorImage"): DEVICE_TABLE,
        ("FillDeviceFunctions", "vkCmdBeginQuery"): DEVICE_TABLE,
        ("FillDeviceFunctions", "vkCmdEndQuery"): DEVICE_TABLE,
        ("FillDeviceFunctions", "vkCmdWriteTimestamp"): DEVICE_TABLE,
        ("FillDeviceFunctions", "vkCmdResetQueryPool"): DEVICE_TABLE,
    },
    "Graphics/src/Texture.cpp": {
        ("Texture::refreshSrgbExpand", "vkCmdPipelineBarrier"): SETTLED,
        ("Texture::RefreshDepthCopy", "vkCmdPipelineBarrier"): SETTLED,
        ("Texture::refreshBlockCopy", "vkCmdPipelineBarrier"): SETTLED,
        ("StorageTexture::storeDrawnRect", "vkCmdCopyBuffer"): SETTLED,
    },
}


def blank(match):
    return re.sub(r'[^\n]', ' ', match.group(0))


def without_comments(text):
    return OPAQUE.sub(lambda match: blank(match) if match.group(0).startswith("/") else match.group(0), text)


def function_of(header):
    header = re.sub(r'(?m)^\s*#.*$', '', header)
    match = re.search(r'([\w:~]+)\s*\(', header)
    if match is None or match.group(1) in CONTROL or "=" in header[:match.start()]:
        return None
    return match.group(1)


def enclosing_functions(text, offsets):
    bare = OPAQUE.sub(blank, text)
    names = {}
    stack = []
    header = 0
    parens = 0
    pending = iter(sorted(offsets))
    wanted = next(pending, None)

    def resolve(through):
        nonlocal wanted
        while wanted is not None and wanted < through:
            names[wanted] = next((name for name, _, _ in stack if name is not None), "file scope")
            wanted = next(pending, None)

    for match in re.finditer(r'[{};()]', bare):
        resolve(match.start())
        token = match.group(0)
        if token == "(":
            parens += 1
        elif token == ")":
            parens = max(0, parens - 1)
        elif token == "{":
            stack.append((function_of(bare[header:match.start()]), header, parens))
            header, parens = match.end(), 0
        elif token == "}":
            opened, parens = stack.pop()[1:] if stack else (header, 0)
            header = opened if parens else match.end()
        elif parens == 0:
            header = match.end()
    resolve(len(bare) + 1)
    return names


def raw_sites(text):
    code = without_comments(text)
    found = [(match.start(), match.group(1)) for match in LOOKUP.finditer(code) if match.group(2) is None]
    found += [(match.start(), match.group(1)) for match in DEVICE_PROC.finditer(code)]
    lines = [match.start() for match in re.finditer('\n', text)]
    functions = enclosing_functions(text, {offset for offset, _ in found})
    return [(bisect_right(lines, offset - 1) + 1, functions[offset], command) for offset, command in sorted(found)]


def scan(root):
    found = {}
    for path in sorted(list((root / "Graphics").rglob("*.[ch]pp")) + list((root / "Execution").rglob("*.[ch]pp"))):
        sites = raw_sites(path.read_text(encoding="utf-8", errors="replace"))
        if sites:
            found[path.relative_to(root).as_posix()] = sites
    return found


def problems(found, audited):
    messages = []
    for name in sorted(found.keys() | audited.keys()):
        expected = audited.get(name, {})
        lines = {}
        for line, function, command in found.get(name, []):
            lines.setdefault((function, command), []).append(line)
        for site, at in sorted(lines.items()):
            if len(at) > (site in expected):
                messages.append(f"{name}: {len(at)} raw {site[1]} pointers in {site[0]}, {int(site in expected)} audited (lines {', '.join(map(str, at))}). A raw pointer called inside an encoding window records ahead of the window's queued commands: call the device table entry, look the command up where it is called, or quiesce, and add the site to AUDITED with its reason")
        for function, command in sorted(expected.keys() - lines.keys()):
            messages.append(f"{name}: no raw {command} pointer in {function}, which AUDITED names: remove the entry")
    return messages


class RawSitesTest(unittest.TestCase):
    def test_a_called_lookup_is_not_a_raw_site(self):
        self.assertEqual(raw_sites('context.Function<PFN_vkCmdDraw>("vkCmdDraw")(commands, 3, 1, 0, 0);'), [])
        self.assertEqual(raw_sites('state->DeviceFunction<PFN_vkCmdDraw>( "vkCmdDraw" ) (commands, 3, 1, 0, 0);'), [])
        self.assertEqual(raw_sites('context.Function<PFN_vkCmdDraw>(\n    "vkCmdDraw")\n    (commands, 3, 1, 0, 0);'), [])

    def test_a_kept_lookup_or_device_proc_pointer_is_a_raw_site(self):
        text = '\n'.join([
            'const auto copy = context.Function<PFN_vkCmdCopyBuffer>("vkCmdCopyBuffer");',
            'int unrelated = 0;',
            'auto write = reinterpret_cast<PFN_vkCmdWriteBufferMarkerAMD>(context.deviceProc(context.device, "vkCmdWriteBufferMarkerAMD"));',
            'functions.cmdDraw = context.Function<PFN_vkCmdDraw>("vkCmdDraw");',
            'const auto device = context.Function<PFN_vkDeviceWaitIdle>("vkDeviceWaitIdle");',
        ])
        self.assertEqual(raw_sites(text), [(1, "file scope", "vkCmdCopyBuffer"), (3, "file scope", "vkCmdWriteBufferMarkerAMD"), (4, "file scope", "vkCmdDraw")])

    def test_a_lookup_split_over_lines_is_a_raw_site(self):
        text = '\n'.join([
            'const auto copy = context.Function<PFN_vkCmdCopyBuffer>(',
            '    "vkCmdCopyBuffer");',
            'auto write = reinterpret_cast<PFN_vkCmdDraw>(context.deviceProc(',
            '    context.device,',
            '    "vkCmdDraw"));',
        ])
        self.assertEqual([(line, command) for line, _, command in raw_sites(text)], [(1, "vkCmdCopyBuffer"), (3, "vkCmdDraw")])

    def test_every_device_proc_pointer_of_a_line_is_counted(self):
        text = 'auto draw = deviceProc(device, "vkCmdDraw"); auto copy = deviceProc(device, "vkCmdCopyBuffer");'
        self.assertEqual([command for _, _, command in raw_sites(text)], ["vkCmdDraw", "vkCmdCopyBuffer"])

    def test_a_commented_lookup_is_not_a_raw_site(self):
        self.assertEqual(raw_sites('// context.Function<PFN_vkCmdDraw>("vkCmdDraw");\n/* deviceProc(device, "vkCmdDraw"); */'), [])

    def test_a_site_names_the_function_that_holds_it(self):
        lookup = 'auto draw = context.Function<PFN_vkCmdDraw>("vkCmdDraw");'
        text = '\n'.join([
            'namespace A {',
            'struct Pass {',
            f'    void Record(int count) const {{ if (count) {{ {lookup} }} }}',
            '};',
            'Owner::Owner(int value) : serial([] { static int next{0}; return next; }()), value(value) {',
            f'    const auto later = [&](int) {{ {lookup} }};',
            '}',
            f'const char brace = \'{{\'; void After() {{ const char* text = "}}"; {lookup} }}',
            '}',
        ])
        self.assertEqual([function for _, function, _ in raw_sites(text)], ["Record", "Owner::Owner", "After"])

    def test_a_site_missing_from_the_audit_or_the_tree_fails(self):
        audited = {"a.cpp": {("Draw", "vkCmdDraw"): "reason"}, "gone.cpp": {("Copy", "vkCmdCopyBuffer"): "reason"}}
        messages = problems({"a.cpp": [(3, "Draw", "vkCmdDraw"), (9, "Draw", "vkCmdDraw")], "new.cpp": [(5, "Draw", "vkCmdDraw")]}, audited)
        self.assertTrue(any(message.startswith("a.cpp: 2 raw vkCmdDraw pointers in Draw, 1 audited (lines 3, 9)") for message in messages))
        self.assertTrue(any(message.startswith("new.cpp: 1 raw vkCmdDraw pointers in Draw, 0 audited (lines 5)") for message in messages))
        self.assertTrue(any(message.startswith("gone.cpp: no raw vkCmdCopyBuffer pointer in Copy") for message in messages))
        self.assertEqual(problems({"a.cpp": [(3, "Draw", "vkCmdDraw")]}, {"a.cpp": {("Draw", "vkCmdDraw"): "reason"}}), [])

    def test_a_site_that_replaces_an_audited_one_fails(self):
        audited = {"a.cpp": {("Draw", "vkCmdDraw"): "reason"}}
        self.assertEqual(len(problems({"a.cpp": [(3, "Other", "vkCmdDraw")]}, audited)), 2)
        self.assertEqual(len(problems({"a.cpp": [(3, "Draw", "vkCmdDrawIndexed")]}, audited)), 2)

    def test_every_audit_entry_names_its_reason(self):
        for name, sites in AUDITED.items():
            self.assertTrue(sites, name)
            for site, reason in sites.items():
                self.assertTrue(reason, (name, site))


class DriverTreeTest(unittest.TestCase):
    def test_the_driver_holds_only_audited_raw_command_pointers(self):
        messages = problems(scan(DRIVER), AUDITED)
        self.assertEqual(messages, [], "\n".join(messages))


if __name__ == "__main__":
    unittest.main(argv=sys.argv[:1])
