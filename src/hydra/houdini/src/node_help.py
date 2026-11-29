"""
Houdini help (F1) for the generated Cycles nodes, and the Markdown shader node reference.

The help is written in Houdini's wiki markup into the "Help" section of each HDA, so F1 on a node
opens it in the help browser. Every parameter entry comes from what the node is built from: the
laid out shader node sockets (blender_layout.node_layout) or the parameter templates of an HDA.

Plain Python except templates_wiki(), which reads hou.ParmTemplate objects. Run it to write the
shader node reference of the manual:

    python node_help.py --json <build>/src/hydra/houdini/shader_nodes.json
        --layouts ../blender_node_layouts.json --markdown ../../../../doc/houdini/nodes.md
"""

import argparse
import json
import math
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import blender_layout  # noqa: E402

MANUAL = "hdCycles manual"


def number(value):
    if isinstance(value, bool):
        return "On" if value else "Off"
    if isinstance(value, float):
        return "%g" % value
    return str(value)


def degrees(value):
    if isinstance(value, (list, tuple)):
        return [degrees(v) for v in value]
    return round(math.degrees(value), 4) if isinstance(value, (int, float)) else value


def socket_default(param):
    """Default of a laid out socket as shown in the node, or "" when it has none."""
    socket = param["socket"]
    value = param["default"]
    if param.get("ramp"):
        return "ramp"
    if value is None or socket["type"] in ("closure", "matrix"):
        return ""
    if param.get("degrees"):
        value = degrees(value)
    if param["menu"]:
        labels = dict(param["menu"])
        return labels.get(value, str(value))
    if socket["type"] == "boolean":
        return "On" if value else "Off"
    if isinstance(value, (list, tuple)):
        return ", ".join(number(v) for v in value)
    if value == "":
        return "(empty)"
    return number(value)


def range_text(low, high, low_strict, high_strict):
    if low_strict and high_strict:
        return "%s to %s" % (number(low), number(high))
    limits = ["minimum %s" % number(low)] if low_strict else []
    limits += ["maximum %s" % number(high)] if high_strict else []
    return "slider %s to %s%s" % (number(low), number(high),
                                  ", " + ", ".join(limits) if limits else "")


def socket_range(param):
    limits = param["range"]
    if not limits:
        return ""
    low, high = limits[:2]
    if param.get("degrees"):
        low, high = degrees(low), degrees(high)
    return range_text(low, high, *limits[2:])


def shader_entries(params):
    """(panel, label, parm, kind, default, range, menu labels, help) of the shown parameters."""
    entries = []
    for param in params:
        if param["hidden"]:
            continue
        socket = param["socket"]
        kind = "shader input" if socket["type"] == "closure" else socket["type"]
        if param.get("degrees"):
            kind += ", degrees"
        menu = [label for _, label in param["menu"]] if param["menu"] else []
        entries.append((param["panel"] or "", param["label"], param.get("parm_ui", socket["name"]),
                        kind, socket_default(param), socket_range(param), menu,
                        param["help"] or ""))
    return entries


def output_names(node_data):
    return [out.get("ui_name") or blender_layout.title(out["name"])
            for out in node_data.get("outputs", []) + blender_layout.extra_outputs(node_data)]


def wiki_text(text):
    """Help text as wiki markup: brackets would start links."""
    return text.replace("[", "\\[").replace("]", "\\]")


def wiki_entry(label, parm, text, details):
    lines = ["", "%s:" % wiki_text(label).replace(":", " "), "    #id: %s" % parm]
    if text:
        lines += ["", "    " + wiki_text(text)]
    if details:
        lines += ["", "    " + " ".join(details)]
    return lines


def wiki_page(title, context, internal, summary, body, parameter_lines, outputs=()):
    lines = ["= %s =" % title, "", "#type: node", "#context: %s" % context,
             "#internal: %s" % internal, "#tags: cycles", "", '"""%s"""' % summary, ""]
    lines += body
    if parameter_lines:
        lines += ["", "@parameters"] + parameter_lines
    if outputs:
        lines += ["", "@outputs"]
        for name in outputs:
            lines += ["", "%s:" % name, "    Output of the Cycles node."]
    return "\n".join(lines) + "\n"


def shader_wiki(node_data, label, params):
    """Help page of a Cycles shader VOP."""
    lines = []
    panel = None
    for entry_panel, entry_label, parm, kind, default, limits, menu, text in \
            shader_entries(params):
        if entry_panel != panel:
            panel = entry_panel
            if panel:
                lines += ["", "== %s ==" % panel]
        details = ["Default `%s`." % default] if default else []
        if limits:
            details.append("Range %s." % limits)
        if menu:
            details.append("Choices: %s." % ", ".join(menu))
        lines += wiki_entry(entry_label, parm, text or kind[:1].upper() + kind[1:] + ".",
                            details)
    body = ["The Cycles %s shader node, laid out like Blender's %s node. Use it inside a USD Cycles "
            "Material Builder. Unconnected inputs use the values below; Blender's defaults where "
            "they differ from the Cycles socket defaults." % (label, label), "",
            "See _Materials_ and _Shader node reference_ in the %s (`materials.md`, "
            "`nodes.md`)." % MANUAL]
    return wiki_page("Cycles " + label, "vop", "cycles_" + node_data["name"],
                     "Cycles %s shader node." % label, body, lines, output_names(node_data))


def template_default(pt, kind):
    if kind == "Toggle":
        return "On" if pt.defaultValue() else "Off"
    if kind == "Menu":
        labels = pt.menuLabels()
        index = pt.defaultValue()
        return labels[index] if 0 <= index < len(labels) else ""
    if kind not in ("Float", "Int", "String"):
        return ""
    values = pt.defaultValue()
    if kind == "String":
        items = pt.menuItems()
        if items and values and values[0] in items:
            return pt.menuLabels()[items.index(values[0])]
        return ", ".join(values) if any(values) else "(empty)"
    return ", ".join(number(v) for v in values)


def template_range(pt, kind):
    """Only the enforced limits: Houdini gives every number a default 0 to 10 slider."""
    if kind not in ("Float", "Int"):
        return ""
    limits = ["minimum %s" % number(pt.minValue())] if pt.minIsStrict() else []
    limits += ["maximum %s" % number(pt.maxValue())] if pt.maxIsStrict() else []
    return ", ".join(limits)


def templates_wiki(templates, depth=2):
    """@parameters lines for hou.ParmTemplates: folders as headings, one entry per parameter."""
    lines = []
    for pt in templates:
        kind = pt.type().name()
        if pt.isHidden() or kind in ("Label", "Separator", "Data"):
            continue
        if kind == "Folder" and pt.folderType().name() != "MultiparmBlock":
            if pt.label():
                lines += ["", "%s %s %s" % ("=" * depth, pt.label(), "=" * depth)]
            lines += templates_wiki(pt.parmTemplates(), min(depth + 1, 3))
            continue
        details = []
        default = template_default(pt, kind)
        if default:
            details.append("Default `%s`." % default)
        limits = template_range(pt, kind)
        if limits:
            details.append(limits[:1].upper() + limits[1:] + ".")
        if kind in ("Menu", "String") and pt.menuLabels():
            details.append("Choices: %s." % ", ".join(pt.menuLabels()))
        lines += wiki_entry(pt.label() or pt.name(), pt.name(), pt.help(), details)
        if kind == "Folder":
            lines += ["", "    Each entry has:"]
            for child in templates_wiki(pt.parmTemplates(), depth):
                lines.append("    " + child if child else "")
    return lines


def hda_wiki(definition, title, context, summary, body):
    """Help page of an HDA from its parameter templates."""
    return wiki_page(title, context, definition.nodeTypeName(), summary, body,
                     templates_wiki(definition.parmTemplateGroup().entries()))


def add_help(definition, text, log=print):
    """Store the help page; a failure only costs the help, never the HDA."""
    try:
        definition.addSection("Help", text if isinstance(text, str) else text())
    except Exception as e:  # noqa: BLE001
        log("No help for %s: %s" % (definition.nodeTypeName(), e))


def md_cell(text):
    return text.replace("|", "\\|").replace("\n", " ")


def markdown(nodes, layouts):
    """The shader node reference: every user-facing node by Tab menu, with its parameters."""
    by_menu = {}
    for node_data in nodes:
        by_menu.setdefault(blender_layout.tab_menu(node_data, layouts), []).append(node_data)
    lines = [
        "# Shader node reference", "",
        "Every Cycles shader node of the USD Cycles Material Builder, grouped like its Tab menu.",
        "Generated from the Cycles node registry and Blender's node layouts by",
        "`src/hydra/houdini/src/node_help.py`, the same data that builds the nodes; do not edit",
        "by hand. **Parameter** is the Houdini parameter name (the USD input is `inputs:<name>`).",
        "Ranges are the slider ranges of the node; *minimum* and *maximum* are enforced limits.",
        "Angles are shown in degrees and written to USD in radians. Inputs without a default are",
        "shader inputs (connect another shader node). Pressing F1 on a node shows the same",
        "list in Houdini's help browser.", "",
        "See [materials.md](materials.md) for how to use the nodes.", ""]
    for menu in sorted(by_menu):
        lines += ["## %s" % menu.replace("/", " > "), ""]
        for node_data in sorted(by_menu[menu], key=lambda n: n["label"]):
            label, _, params = node_params(node_data, layouts)
            lines += ["### Cycles %s" % label, "",
                      "Node type `cycles_%s`. Outputs: %s." % (
                          node_data["name"], ", ".join(output_names(node_data)) or "none"), ""]
            entries = shader_entries(params)
            if entries:
                lines += ["| Input | Parameter | Default | Range or choices | Description |",
                          "|---|---|---|---|---|"]
            for panel, entry_label, parm, kind, default, limits, menu_labels, text in entries:
                choices = ", ".join(menu_labels) if menu_labels else limits
                lines.append("| %s | `%s` | %s | %s | %s |" % (
                    md_cell((panel + " > " if panel else "") + entry_label), parm,
                    md_cell(default), md_cell(choices),
                    md_cell(text or kind[:1].upper() + kind[1:])))
            lines.append("")
    return "\n".join(lines)


def node_params(node_data, layouts):
    """shader2hda.node_params without Houdini."""
    label, panels, params = blender_layout.node_layout(node_data, layouts, [])
    blender_layout.name_params(params)
    return label, panels, params


def main():
    parser = argparse.ArgumentParser(description="Write the Markdown shader node reference")
    parser.add_argument("--json", required=True, help="Path to shader_nodes.json")
    parser.add_argument("--layouts", required=True, help="Path to blender_node_layouts.json")
    parser.add_argument("--markdown", required=True, help="Markdown file to write")
    args = parser.parse_args()
    with open(args.json) as f:
        nodes = [n for n in json.load(f)["nodes"]
                 if not (n["name"].startswith("convert_") or n["name"] == "output")]
    with open(args.layouts) as f:
        layouts = json.load(f)
    with open(args.markdown, "w", newline="\n", encoding="utf-8") as f:
        f.write(markdown(nodes, layouts))
    print("Wrote %s (%d nodes)" % (args.markdown, len(nodes)))


if __name__ == "__main__":
    main()
