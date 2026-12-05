#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Inspect the mapped vec4 at submission of selected indexed draws.
Scope: converted GFXReconstruct JSONL, ordinary graphics UBO and image
descriptors. This is not a GPU write-history or replay oracle."""
import argparse
import json
import struct
from pathlib import Path


def inspect(trace, buffer_id, image_id, index_count):
    bindings, templates, descriptors, views, commands = {}, {}, {}, {}, {}
    memory = bytearray()
    memory_id = base = None
    writes = []
    descriptor_events = {}
    command_pools, command_states = {}, {}

    def invalidate(cb, state):
        commands.pop(cb, None)
        command_states[cb] = state

    def sources(offset):
        # Resolve the newest captured write for each of just 16 queried bytes.
        # Keep interval metadata rather than another 64 MiB shadow buffer.
        remaining = set(range(16))
        result = []
        for event, kind, start, end in reversed(writes):
            covered = sorted(j for j in remaining if start <= offset+j < end)
            if covered:
                result.append({"event": event, "kind": kind, "vec4_bytes": covered})
                remaining.difference_update(covered)
            if not remaining:
                break
        if remaining:
            raise ValueError("missing mapped-byte provenance")
        return result

    def blob(a, size):
        root = trace.parent.resolve()
        path = (root / a["data"]).resolve()
        if not path.is_relative_to(root):
            raise ValueError("blob outside trace directory")
        data = path.read_bytes()
        if len(data) != size:
            raise ValueError("blob size mismatch")
        return data

    with trace.open() as stream:
        for line in stream:
            r = json.loads(line)
            f = r.get("function") or r.get("meta") or {}
            n, a, i = f.get("name"), f.get("args", {}), r.get("index")
            if f.get("return", "VK_SUCCESS") != "VK_SUCCESS":
                continue
            if n == "vkBindBufferMemory":
                bindings[a["buffer"]] = (a["memory"], a["memoryOffset"])
            elif n == "InitBufferCommand" and a["buffer_id"] == buffer_id:
                memory_id, base = bindings[buffer_id]
                memory = bytearray(blob(a, a["data_size"]))
                writes = [(i, n, 0, len(memory))]
            elif n == "FillMemoryCommand" and a["memory_id"] == memory_id:
                offset = a["offset"] - base
                data = blob(a, a["size"])
                lo, hi = max(offset, 0), min(offset + len(data), len(memory))
                if hi > lo:
                    memory[lo:hi] = data[lo-offset:hi-offset]
                    writes.append((i, n, lo, hi))
            elif n == "vkCreateImageView":
                views[a["pView"]] = a["pCreateInfo"]["image"]
            elif n in ("vkCreateDescriptorUpdateTemplate", "vkCreateDescriptorUpdateTemplateKHR"):
                templates[a["pDescriptorUpdateTemplate"]] = a["pCreateInfo"]["pDescriptorUpdateEntries"]
            elif n in ("vkUpdateDescriptorSetWithTemplate", "vkUpdateDescriptorSetWithTemplateKHR"):
                entries = templates.get(a["descriptorUpdateTemplate"], [])
                if not entries:
                    raise ValueError("missing descriptor template")
                types = {e["descriptorType"] for e in entries}
                if types == {"VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER"}:
                    field = "bufferInfos"
                elif types == {"VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER"}:
                    field = "imageInfos"
                else:
                    raise ValueError("unsupported descriptor template types")
                infos = a["pData"].get(field) or []
                if len(infos) != sum(e["descriptorCount"] for e in entries):
                    raise ValueError("template count mismatch")
                k = 0
                for e in entries:
                    for j in range(e["descriptorCount"]):
                        key = (a["descriptorSet"], e["dstBinding"], e["dstArrayElement"]+j)
                        descriptors[key] = infos[k]
                        descriptor_events[key] = i
                        k += 1
            elif n == "vkUpdateDescriptorSets":
                for d in a.get("pDescriptorWrites") or []:
                    for j, info in enumerate(d.get("pImageInfo") or d.get("pBufferInfo") or []):
                        key = (d["dstSet"], d["dstBinding"], d["dstArrayElement"]+j)
                        descriptors[key] = info
                        descriptor_events[key] = i
                if a.get("descriptorCopyCount"):
                    raise ValueError("descriptor copies not supported")
            elif n == "vkAllocateCommandBuffers":
                for cb in a["pCommandBuffers"]:
                    command_pools[cb] = a["pAllocateInfo"]["commandPool"]
                    invalidate(cb, "initial")
            elif n == "vkFreeCommandBuffers":
                for cb in a.get("pCommandBuffers") or []:
                    command_pools.pop(cb, None)
                    invalidate(cb, "freed")
            elif n in ("vkResetCommandPool", "vkDestroyCommandPool"):
                pool = a["commandPool"]
                for cb, owner in list(command_pools.items()):
                    if owner == pool:
                        if n == "vkDestroyCommandPool":
                            command_pools.pop(cb)
                            invalidate(cb, "freed")
                        else:
                            invalidate(cb, "initial")
            elif n == "vkBeginCommandBuffer":
                cb = a["commandBuffer"]
                if command_states.get(cb) == "freed":
                    raise ValueError(f"command buffer {cb} freed before begin")
                commands[cb] = ({}, [])
                if cb in command_states:
                    command_states[cb] = "recording"
            elif n == "vkEndCommandBuffer":
                cb = a["commandBuffer"]
                if cb in command_states:
                    if command_states[cb] != "recording":
                        raise ValueError(f"command buffer {cb} not recording at end")
                    command_states[cb] = "executable"
            elif n == "vkResetCommandBuffer":
                cb = a["commandBuffer"]
                if command_states.get(cb) == "freed":
                    raise ValueError(f"command buffer {cb} freed before reset")
                commands.pop(cb, None)
                if cb in command_states:
                    command_states[cb] = "initial"
            elif n == "vkCmdBindDescriptorSets" and a["pipelineBindPoint"] == "VK_PIPELINE_BIND_POINT_GRAPHICS":
                sets, _ = commands.setdefault(a["commandBuffer"], ({}, []))
                for j, ds in enumerate(a["pDescriptorSets"]):
                    sets[a["firstSet"]+j] = ds
            elif n == "vkCmdDrawMultiIndexedEXT" and any(
                x["indexCount"] == index_count for x in a.get("pIndexInfo", [])
            ):
                sets, draws = commands.setdefault(a["commandBuffer"], ({}, []))
                draws.append((i, sets.get(1), sets.get(2)))
            elif n == "vkQueueSubmit":
                for sub in a.get("pSubmits") or []:
                    for cb in sub.get("pCommandBuffers") or []:
                        if cb in command_states and command_states[cb] != "executable":
                            raise ValueError(f"command buffer {cb} not executable at submit")
                        for di, s1, s2 in commands.get(cb, ({}, []))[1]:
                            sampler = descriptors.get((s2, 128, 0), {})
                            if views.get(sampler.get("imageView")) != image_id:
                                continue
                            u = descriptors.get((s1, 9, 3), {})
                            if u.get("buffer") != buffer_id:
                                continue
                            off = u["offset"] + 64
                            size = u["range"]
                            if not isinstance(size, int) or size < 80:
                                raise ValueError("vec4 outside explicit descriptor range")
                            if off < 0 or off+16 > len(memory):
                                raise ValueError("vec4 outside mapped snapshot")
                            yield {"submit": i, "draw": di, "buffer_offset": off,
                                   "range": size, "vec4": struct.unpack_from("<4f", memory, off),
                                   "descriptor_event": descriptor_events[(s1, 9, 3)],
                                   "mapped_sources": sources(off)}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("trace", type=Path)
    for name in ("buffer-id", "image-id", "index-count"):
        p.add_argument("--"+name, type=int, required=True)
    a = p.parse_args()
    count = 0
    for result in inspect(a.trace, a.buffer_id, a.image_id, a.index_count):
        print(json.dumps(result))
        count += 1
    if not count:
        p.exit(1, "no matching submitted draws\n")


if __name__ == "__main__":
    main()
