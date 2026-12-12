#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Inspect the mapped vec4 at submission of selected indexed draws.
Scope: converted GFXReconstruct JSONL, ordinary graphics UBO and image
descriptors. This is not a GPU write-history or replay oracle."""
import argparse
import json
import struct
from pathlib import Path


def array(args, field, count):
    values = args.get(field)
    if values is None and args.get(count) == 0:
        return []
    if not isinstance(values, list) or args.get(count, len(values)) != len(values):
        raise ValueError(f"invalid {field} or {count}")
    return values


def submitted_buffers(name, args):
    for sub in array(args, "pSubmits", "submitCount"):
        if name == "vkQueueSubmit":
            yield from array(sub, "pCommandBuffers", "commandBufferCount")
        else:
            for info in array(sub, "pCommandBufferInfos", "commandBufferInfoCount"):
                if not isinstance(info, dict) or not info.get("commandBuffer"):
                    raise ValueError("invalid submit2 command buffer")
                yield info["commandBuffer"]


def inspect(trace, buffer_id, image_id, index_count, *, include_peers=False):
    bindings, templates, descriptors, views, commands = {}, {}, {}, {}, {}
    memory = bytearray()
    memory_id = base = None
    writes = []
    descriptor_events, keys_by_set = {}, {}
    command_pools, command_states = {}, {}
    owners, generations = {}, {}

    def record(key, info, event):
        descriptors[key] = info
        descriptor_events[key] = event
        keys_by_set.setdefault(key[0], set()).add(key)

    def retire(ds):
        owners.pop(ds, None)
        generations[ds] = generations.get(ds, 0) + 1
        for key in keys_by_set.pop(ds, ()):
            descriptors.pop(key)
            descriptor_events.pop(key)

    def resolve(binding):
        if binding is None:
            return None
        ds, gen, dynamic = binding
        if generations.get(ds, 0) != gen:
            raise ValueError("descriptor set lifetime ended before submit")
        if dynamic:
            raise ValueError("dynamic offsets in selected descriptor bind")
        return ds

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
            if n in ("vkBindBufferMemory", "vkBindBufferMemory2", "vkBindBufferMemory2KHR"):
                infos = [a] if n == "vkBindBufferMemory" else array(a, "pBindInfos", "bindInfoCount")
                if not infos:
                    raise ValueError("empty buffer binding batch")
                for info in infos:
                    if (not isinstance(info, dict) or not info.get("buffer") or not info.get("memory")
                            or type(info.get("memoryOffset")) is not int or info["memoryOffset"] < 0):
                        raise ValueError("invalid buffer binding")
                    if info["buffer"] == buffer_id and buffer_id in bindings:
                        raise ValueError("selected buffer rebound")
                    if info["buffer"] == buffer_id:
                        bindings[buffer_id] = (info["memory"], info["memoryOffset"])
            elif ((n == "vkDestroyBuffer" and a.get("buffer") == buffer_id)
                  or (n == "vkFreeMemory" and memory_id is not None and a.get("memory") == memory_id)):
                bindings.pop(buffer_id, None)
                memory_id, base = None, None
                memory, writes = bytearray(), []
                for key in [k for k, v in descriptors.items() if v.get("buffer") == buffer_id]:
                    descriptors.pop(key)
                    descriptor_events.pop(key)
                    keys_by_set[key[0]].discard(key)
            elif n == "InitBufferCommand" and a["buffer_id"] == buffer_id:
                if buffer_id not in bindings:
                    raise ValueError("snapshot without a successful buffer binding")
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
            elif n == "vkDestroyImageView":
                views.pop(a["imageView"], None)
            elif n in ("vkDestroyDescriptorUpdateTemplate", "vkDestroyDescriptorUpdateTemplateKHR"):
                templates.pop(a["descriptorUpdateTemplate"], None)
            elif n == "vkAllocateDescriptorSets":
                alloc = a["pAllocateInfo"]
                sets = array(a, "pDescriptorSets", "descriptorSetCount")
                if alloc.get("descriptorSetCount", len(sets)) != len(sets):
                    raise ValueError("invalid descriptor allocation")
                for ds in sets:
                    retire(ds)
                    owners[ds] = alloc["descriptorPool"]
            elif n == "vkFreeDescriptorSets":
                for ds in array(a, "pDescriptorSets", "descriptorSetCount"):
                    retire(ds)
            elif n in ("vkResetDescriptorPool", "vkDestroyDescriptorPool"):
                for ds, pool in list(owners.items()):
                    if pool == a["descriptorPool"]:
                        retire(ds)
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
                        record(key, infos[k], i)
                        k += 1
            elif n == "vkUpdateDescriptorSets":
                direct = a.get("pDescriptorWrites") or []
                if a.get("descriptorWriteCount", len(direct)) != len(direct):
                    raise ValueError("descriptor write count mismatch")
                for d in direct:
                    kind = d.get("descriptorType")
                    if kind is None:  # Older synthetic inputs omit the type.
                        infos = d.get("pImageInfo") or d.get("pBufferInfo") or []
                    elif kind in ("VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER", "VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC"):
                        infos = array(d, "pBufferInfo", "descriptorCount")
                    elif kind in ("VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER", "VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE"):
                        infos = array(d, "pImageInfo", "descriptorCount")
                    else:
                        continue
                    if d.get("descriptorCount", len(infos)) != len(infos):
                        raise ValueError("descriptor count mismatch")
                    for j, info in enumerate(infos):
                        if kind == "VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC":
                            info = dict(info, dynamic=True)
                        key = (d["dstSet"], d["dstBinding"], d["dstArrayElement"]+j)
                        record(key, info, i)
                if a.get("descriptorCopyCount") or a.get("pDescriptorCopies"):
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
            elif n in ("vkCmdBindDescriptorSets2", "vkCmdBindDescriptorSets2KHR"):
                raise ValueError("unsupported stage-specific descriptor bind")
            elif n == "vkCmdBindDescriptorSets" and a["pipelineBindPoint"] == "VK_PIPELINE_BIND_POINT_GRAPHICS":
                sets, _ = commands.setdefault(a["commandBuffer"], ({}, []))
                dynamic = bool(a.get("dynamicOffsetCount") or a.get("pDynamicOffsets"))
                for j, ds in enumerate(array(a, "pDescriptorSets", "descriptorSetCount")):
                    sets[a["firstSet"]+j] = (ds, generations.get(ds, 0), dynamic)
            elif ((n == "vkCmdDrawIndexed" and a["indexCount"] == index_count)
                  or (n == "vkCmdDrawMultiIndexedEXT" and any(
                      x["indexCount"] == index_count for x in a.get("pIndexInfo", [])))):
                sets, draws = commands.setdefault(a["commandBuffer"], ({}, []))
                draws.append((i, sets.get(1), sets.get(2)))
            elif n in ("vkQueueSubmit", "vkQueueSubmit2", "vkQueueSubmit2KHR"):
                for cb in submitted_buffers(n, a):
                    if cb in command_states and command_states[cb] != "executable":
                        raise ValueError(f"command buffer {cb} not executable at submit")
                    for di, s1, s2 in commands.get(cb, ({}, []))[1]:
                        s2 = resolve(s2)
                        sampler = descriptors.get((s2, 128, 0), {})
                        image = views.get(sampler.get("imageView"))
                        if image is None or (not include_peers and image != image_id):
                            continue
                        s1 = resolve(s1)
                        u = descriptors.get((s1, 9, 3), {})
                        if u.get("buffer") != buffer_id:
                            continue
                        if u.get("dynamic"):
                            raise ValueError("dynamic uniform descriptor")
                        if type(u.get("offset")) is not int or u["offset"] < 0:
                            raise ValueError("invalid uniform offset")
                        off = u["offset"] + 64
                        size = u["range"]
                        if type(size) is not int or size < 80:
                            raise ValueError("vec4 outside explicit descriptor range")
                        if off < 0 or off+16 > len(memory):
                            raise ValueError("vec4 outside mapped snapshot")
                        result = {"submit": i, "draw": di, "buffer_offset": off,
                                  "range": size, "vec4": struct.unpack_from("<4f", memory, off),
                                  "descriptor_event": descriptor_events[(s1, 9, 3)],
                                  "mapped_sources": sources(off)}
                        if include_peers:
                            result.update(image=image, target=image == image_id,
                                          image_descriptor_event=descriptor_events[(s2, 128, 0)])
                        yield result


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("trace", type=Path)
    for name in ("buffer-id", "image-id", "index-count"):
        p.add_argument("--"+name, type=int, required=True)
    p.add_argument("--include-peers", action="store_true",
                   help="include other images matching the same buffer, slots and index count")
    a = p.parse_args()
    count = 0
    for result in inspect(a.trace, a.buffer_id, a.image_id, a.index_count, include_peers=a.include_peers):
        print(json.dumps(result))
        count += result.get("target", True)
    if not count:
        p.exit(1, "no matching submitted draws\n")


if __name__ == "__main__":
    main()
