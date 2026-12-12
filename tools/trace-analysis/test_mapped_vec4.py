# SPDX-License-Identifier: MIT
import json
import struct
import tempfile
import unittest
from pathlib import Path
from mapped_vec4 import inspect


class TraceTest(unittest.TestCase):
    def test_submit_state_and_reset(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            trace = root / "trace.jsonl"
            rows = []

            def emit(name, meta=False, **args):
                rows.append({"index": len(rows)+1,
                             "meta" if meta else "function": {"name": name, "args": args}})

            def update(offset):
                emit("vkUpdateDescriptorSetWithTemplate", descriptorSet=1,
                     descriptorUpdateTemplate=8,
                     pData={"bufferInfos": [{"buffer": 10, "offset": offset, "range": 96}]})

            def submit():
                emit("vkQueueSubmit", pSubmits=[{"pCommandBuffers": [3]}])

            (root / "init").write_bytes(bytes(512))
            (root / "fill").write_bytes(struct.pack("<4f", 0.5, 0.25, 0.75, 1))
            emit("vkBindBufferMemory", buffer=10, memory=11, memoryOffset=256)
            emit("InitBufferCommand", True, buffer_id=10, data_size=512, data="init")
            emit("vkCreateImageView", pView=7, pCreateInfo={"image": 12})
            emit("vkUpdateDescriptorSets", pDescriptorWrites=[{
                "dstSet": 2, "dstBinding": 128, "dstArrayElement": 0,
                "pImageInfo": [{"imageView": 7}]}])
            emit("vkCreateDescriptorUpdateTemplate", pDescriptorUpdateTemplate=8,
                 pCreateInfo={"pDescriptorUpdateEntries": [{
                     "dstBinding": 9, "dstArrayElement": 3, "descriptorCount": 1,
                     "descriptorType": "VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER"}]})
            update(0)
            emit("vkBeginCommandBuffer", commandBuffer=3)
            emit("vkCmdBindDescriptorSets", commandBuffer=3, pipelineBindPoint="VK_PIPELINE_BIND_POINT_GRAPHICS",
                 firstSet=1, pDescriptorSets=[1, 2])
            emit("vkCmdDrawMultiIndexedEXT", commandBuffer=3, pIndexInfo=[{"indexCount": 99}])
            update(128)
            emit("FillMemoryCommand", True, memory_id=11, offset=256+128+64, size=16, data="fill")
            # Partial overwrite changes only the last float; a neighbouring
            # write must not become a source of the selected vec4.
            (root / "last").write_bytes(struct.pack("<f", 0.125))
            emit("FillMemoryCommand", True, memory_id=11, offset=256+128+64+12, size=4, data="last")
            emit("FillMemoryCommand", True, memory_id=11, offset=256+128+64+16, size=4, data="last")
            submit()
            emit("vkResetCommandBuffer", commandBuffer=3)
            submit()
            trace.write_text("\n".join(map(json.dumps, rows)))
            result = list(inspect(trace, 10, 12, 99))
            self.assertEqual(len(result), 1)
            self.assertEqual(result[0]["buffer_offset"], 192)
            self.assertEqual(result[0]["vec4"], (0.5, 0.25, 0.75, 0.125))
            self.assertEqual(result[0]["descriptor_event"], 10)
            self.assertEqual(result[0]["mapped_sources"], [
                {"event": 12, "kind": "FillMemoryCommand", "vec4_bytes": list(range(12, 16))},
                {"event": 11, "kind": "FillMemoryCommand", "vec4_bytes": list(range(12))},
            ])
            self.assertEqual(list(inspect(trace, 10, 13, 99)), [])
            self.assertEqual(list(inspect(trace, 10, 12, 100)), [])

            trace.write_text("\n".join(map(json.dumps, rows[:10] + rows[13:])))
            initial = list(inspect(trace, 10, 12, 99))[0]
            self.assertEqual(initial["vec4"], (0, 0, 0, 0))
            self.assertEqual(initial["mapped_sources"], [
                {"event": 2, "kind": "InitBufferCommand", "vec4_bytes": list(range(16))},
            ])

            # The image selector is also late-bound. A template update
            # replacing the atlas after recording must not leave a stale match.
            image_template = {"function": {"name": "vkCreateDescriptorUpdateTemplate",
                "args": {"pDescriptorUpdateTemplate": 19, "pCreateInfo": {
                    "pDescriptorUpdateEntries": [{"dstBinding": 128,
                        "dstArrayElement": 0, "descriptorCount": 1,
                        "descriptorType": "VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER"}]}}}}
            image_update = {"function": {"name": "vkUpdateDescriptorSetWithTemplate",
                "args": {"descriptorSet": 2, "descriptorUpdateTemplate": 19,
                    "pData": {"imageInfos": [{"imageView": 8}], "bufferInfos": []}}}}
            alternate_view = {"function": {"name": "vkCreateImageView",
                "args": {"pView": 8, "pCreateInfo": {"image": 13}}}}
            changed = rows[:13] + [image_template, alternate_view, image_update] + rows[13:]
            trace.write_text("\n".join(json.dumps(dict(row, index=i))
                                       for i, row in enumerate(changed, 1)))
            self.assertEqual(list(inspect(trace, 10, 12, 99)), [])
            self.assertEqual(len(list(inspect(trace, 10, 13, 99))), 1)

            # A descriptor initialized only through a template must match too.
            changed = [row for row in changed if row is not rows[3]]
            trace.write_text("\n".join(json.dumps(dict(row, index=i))
                                       for i, row in enumerate(changed, 1)))
            self.assertEqual(len(list(inspect(trace, 10, 13, 99))), 1)

            image_template["function"]["name"] += "KHR"
            image_update["function"]["name"] += "KHR"
            def write_changed():
                trace.write_text(chr(10).join(json.dumps(dict(row, index=i))
                                             for i, row in enumerate(changed, 1)))
            write_changed()
            self.assertEqual(len(list(inspect(trace, 10, 13, 99))), 1)

            image_update["function"]["args"]["pData"]["imageInfos"] = []
            write_changed()
            with self.assertRaisesRegex(ValueError, "template count"):
                list(inspect(trace, 10, 13, 99))
            image_update["function"]["args"]["pData"]["imageInfos"] = [{"imageView": 8}]
            entries = image_template["function"]["args"]["pCreateInfo"]["pDescriptorUpdateEntries"]
            entries[0]["descriptorType"] = "VK_DESCRIPTOR_TYPE_STORAGE_IMAGE"
            write_changed()
            with self.assertRaisesRegex(ValueError, "unsupported descriptor template"):
                list(inspect(trace, 10, 13, 99))
            entries[0]["descriptorType"] = "VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER"
            image_update["function"]["args"]["descriptorUpdateTemplate"] = 20
            write_changed()
            with self.assertRaisesRegex(ValueError, "missing descriptor template"):
                list(inspect(trace, 10, 13, 99))

            rows[9]["function"]["args"]["pData"]["bufferInfos"][0]["range"] = 79
            trace.write_text("\n".join(map(json.dumps, rows)))
            with self.assertRaisesRegex(ValueError, "range"):
                list(inspect(trace, 10, 12, 99))

    def test_tracked_command_lifetime(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            trace = root / "trace.jsonl"
            (root / "init").write_bytes(bytes(256))

            def event(name, result=None, **args):
                f = {"name": name, "args": args}
                if result is not None:
                    f["return"] = result
                return {"function": f}

            def alloc(pool, cb):
                return event("vkAllocateCommandBuffers",
                             pAllocateInfo={"commandPool": pool},
                             pCommandBuffers=[cb])

            def record(cb, count=99):
                return [
                    event("vkBeginCommandBuffer", commandBuffer=cb),
                    event("vkCmdBindDescriptorSets", commandBuffer=cb,
                          pipelineBindPoint="VK_PIPELINE_BIND_POINT_GRAPHICS",
                          firstSet=1, pDescriptorSets=[1, 2]),
                    event("vkCmdDrawMultiIndexedEXT", commandBuffer=cb,
                          pIndexInfo=[{"indexCount": count}]),
                    event("vkEndCommandBuffer", commandBuffer=cb),
                ]

            def submit(*cbs):
                return event("vkQueueSubmit",
                             pSubmits=[{"pCommandBuffers": list(cbs)}])

            init = event("InitBufferCommand", buffer_id=10, data_size=256, data="init")
            base = [
                event("vkBindBufferMemory", buffer=10, memory=11, memoryOffset=0),
                {"meta": init["function"]},
                event("vkCreateImageView", pView=7, pCreateInfo={"image": 12}),
                event("vkUpdateDescriptorSets", pDescriptorWrites=[
                    {"dstSet": 1, "dstBinding": 9, "dstArrayElement": 3,
                     "pBufferInfo": [{"buffer": 10, "offset": 0, "range": 96}]},
                    {"dstSet": 2, "dstBinding": 128, "dstArrayElement": 0,
                     "pImageInfo": [{"imageView": 7}]},
                ]),
                alloc(20, 3), alloc(21, 4),
            ]
            recorded = base + record(3) + record(4)

            def run(rows):
                trace.write_text("\n".join(json.dumps(dict(row, index=i))
                                           for i, row in enumerate(rows, 1)))
                return list(inspect(trace, 10, 12, 99))

            self.assertEqual(len(run(recorded + [submit(3, 4)])), 2)
            failed = event("vkResetCommandPool", "VK_ERROR_OUT_OF_DEVICE_MEMORY",
                           commandPool=20)
            self.assertEqual(len(run(recorded + [failed, submit(3, 4)])), 2)
            reset = event("vkResetCommandPool", commandPool=20)
            self.assertEqual(len(run(recorded + [reset, submit(4)])), 1)
            with self.assertRaisesRegex(ValueError, "command buffer.*not executable"):
                run(recorded + [reset, submit(3)])
            self.assertEqual(len(run(recorded + [reset] + record(3, 100)
                                     + [submit(3, 4)])), 1)
            free = event("vkFreeCommandBuffers", commandPool=20, pCommandBuffers=[3])
            destroy = event("vkDestroyCommandPool", commandPool=20)
            individual = event("vkResetCommandBuffer", commandBuffer=3)
            for transition in (free, destroy, individual):
                with self.subTest(transition=transition):
                    self.assertEqual(len(run(recorded + [transition, submit(4)])), 1)
                    with self.assertRaisesRegex(ValueError, "command buffer.*not executable"):
                        run(recorded + [transition, submit(3)])
            for retire in (free, destroy):
                self.assertEqual(len(run(recorded + [retire, alloc(22, 3)]
                                         + record(3) + [submit(3, 4)])), 2)
                with self.assertRaisesRegex(ValueError, "command buffer.*not executable"):
                    run(recorded + [retire, alloc(22, 3), submit(3)])
            with self.assertRaisesRegex(ValueError, "command buffer.*not executable"):
                run(base + record(3)[:-1] + [submit(3)])
            with self.assertRaisesRegex(ValueError, "command buffer.*not recording"):
                run(base + [event("vkEndCommandBuffer", commandBuffer=3)])
            with self.assertRaisesRegex(ValueError, "command buffer.*freed"):
                run(recorded + [free] + record(3))
            with self.assertRaisesRegex(ValueError, "command buffer.*freed"):
                run(recorded + [free, individual])


class MaterialTest(unittest.TestCase):
    def event(self, name, **args):
        return {"function": {"name": name, "args": args}}

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        self.trace = root / "trace.jsonl"
        initial = bytearray(512)
        struct.pack_into("<4f", initial, 64, 0, 0, 1, 1)
        struct.pack_into("<4f", initial, 320, 1, 1, 1, 1)
        (root / "initial").write_bytes(initial)
        self.bind = dict(buffer=10, memory=11, memoryOffset=256)
        e = self.event
        self.alloc = e("vkAllocateDescriptorSets", pAllocateInfo={"descriptorPool": 20,
                      "descriptorSetCount": 2}, pDescriptorSets=[1, 2])
        self.ubo = dict(dstSet=1, dstBinding=9, dstArrayElement=3, descriptorCount=1,
                        descriptorType="VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER",
                        pBufferInfo=[{"buffer": 10, "offset": 0, "range": 96}])
        self.tex = dict(dstSet=2, dstBinding=128, dstArrayElement=0, descriptorCount=1,
                        descriptorType="VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER",
                        pImageInfo=[{"imageView": 7}])
        self.base = [
            e("vkBindBufferMemory", **self.bind),
            {"meta": {"name": "InitBufferCommand", "args": dict(buffer_id=10, data_size=512, data="initial")}},
            e("vkCreateImageView", pView=7, pCreateInfo={"image": 12}),
            e("vkCreateImageView", pView=8, pCreateInfo={"image": 13}),
            self.alloc,
            e("vkUpdateDescriptorSets", pDescriptorWrites=[self.ubo, self.tex]),
        ]
        self.record = [
            e("vkBeginCommandBuffer", commandBuffer=3),
            e("vkCmdBindDescriptorSets", commandBuffer=3, pipelineBindPoint="VK_PIPELINE_BIND_POINT_GRAPHICS",
              firstSet=1, pDescriptorSets=[1, 2]),
            e("vkCmdDrawMultiIndexedEXT", commandBuffer=3, pIndexInfo=[{"indexCount": 99}]),
            e("vkEndCommandBuffer", commandBuffer=3),
        ]
        self.submit = e("vkQueueSubmit", pSubmits=[{"pCommandBuffers": [3]}])

    def inspect(self, rows, **kwargs):
        self.trace.write_text("\n".join(json.dumps(dict(r, index=i)) for i, r in enumerate(rows, 1)))
        return list(inspect(self.trace, 10, 12, 99, **kwargs))

    def test_submit_bind_matrix(self):
        e = self.event
        for bind in ("vkBindBufferMemory", "vkBindBufferMemory2", "vkBindBufferMemory2KHR"):
            for submit in ("vkQueueSubmit", "vkQueueSubmit2", "vkQueueSubmit2KHR"):
                for multi in (False, True):
                    with self.subTest(bind=bind, submit=submit, multi=multi):
                        rows = self.base + self.record + [self.submit]
                        if bind != "vkBindBufferMemory":
                            rows[0] = e(bind, bindInfoCount=2, pBindInfos=[dict(self.bind, buffer=20), self.bind])
                        if submit != "vkQueueSubmit":
                            rows[-1] = e(submit, submitCount=1, pSubmits=[{
                                "commandBufferInfoCount": 1, "pCommandBufferInfos": [{"commandBuffer": 3}]}])
                        if not multi:
                            rows[8] = e("vkCmdDrawIndexed", commandBuffer=3, indexCount=99)
                        result, = self.inspect(rows)
                        self.assertEqual((result["draw"], result["descriptor_event"], result["submit"]), (9, 6, 11))
                        self.assertEqual(result["vec4"], (0, 0, 1, 1))
                        self.assertNotIn("target", result)

    def test_peer_and_typed_payloads(self):
        self.ubo["pImageInfo"] = [{"imageView": 8}]  # Ignored by a UBO write.
        self.tex["pBufferInfo"] = self.ubo["pBufferInfo"]
        update = self.event("vkUpdateDescriptorSets", pDescriptorWrites=[
            dict(self.ubo, pBufferInfo=[{"buffer": 10, "offset": 256, "range": 96}]),
            dict(self.tex, pImageInfo=[{"imageView": 8}])])
        rows = self.base + self.record + [self.submit, update, self.submit]
        self.assertEqual(len(self.inspect(rows)), 1)
        a, b = self.inspect(rows, include_peers=True)
        self.assertEqual((a["target"], a["image"], a["vec4"]), (True, 12, (0, 0, 1, 1)))
        self.assertEqual((b["target"], b["image"], b["vec4"]), (False, 13, (1, 1, 1, 1)))
        self.assertEqual((a["image_descriptor_event"], b["image_descriptor_event"]), (6, 12))

    def test_lifetimes(self):
        e = self.event
        for transition in [e("vkResetDescriptorPool", descriptorPool=20),
                           e("vkDestroyDescriptorPool", descriptorPool=20),
                           e("vkFreeDescriptorSets", descriptorPool=20, pDescriptorSets=[1]),
                           self.alloc]:
            with self.subTest(event=transition):
                with self.assertRaisesRegex(ValueError, "lifetime"):
                    self.inspect(self.base + self.record + [transition, self.submit])
        reset = e("vkResetDescriptorPool", descriptorPool=20)
        again = self.base + [reset, self.alloc]
        self.assertEqual(self.inspect(again + self.record + [self.submit]), [])
        self.assertEqual(len(self.inspect(again + [self.base[-1]] + self.record + [self.submit])), 1)
        with self.assertRaisesRegex(ValueError, "lifetime"):
            self.inspect(self.base + self.record + [reset, self.alloc, self.base[-1], self.submit])
        foreign = e("vkResetDescriptorPool", descriptorPool=21)
        reset["function"]["return"] = "VK_ERROR_OUT_OF_DEVICE_MEMORY"
        self.assertEqual(len(self.inspect(self.base + self.record + [reset, foreign, self.submit])), 1)

    def test_dynamic_scope(self):
        rows = self.base + self.record + [self.submit]
        args = self.record[1]["function"]["args"]
        args.update(dynamicOffsetCount=1, pDynamicOffsets=[256])
        with self.assertRaisesRegex(ValueError, "dynamic"):
            self.inspect(rows)
        args.update(dynamicOffsetCount=0, pDynamicOffsets=[])
        self.ubo["descriptorType"] += "_DYNAMIC"
        with self.assertRaisesRegex(ValueError, "dynamic"):
            self.inspect(rows)

    def test_incomplete_batches(self):
        for suffix in ("", "KHR"):
            bind = self.event("vkBindBufferMemory2"+suffix, pBindInfos=[self.bind], bindInfoCount=2)
            with self.assertRaisesRegex(ValueError, "pBindInfos"):
                self.inspect([bind]+self.base[1:])
            bind["function"]["return"] = "VK_ERROR_OUT_OF_DEVICE_MEMORY"
            with self.assertRaisesRegex(ValueError, "snapshot"):
                self.inspect([bind]+self.base[1:])
            submit = self.event("vkQueueSubmit2"+suffix, pSubmits=[{
                "commandBufferInfoCount": 2, "pCommandBufferInfos": [{"commandBuffer": 3}]}])
            with self.assertRaisesRegex(ValueError, "pCommandBufferInfos"):
                self.inspect(self.base+self.record+[submit])
            submit["function"]["return"] = "VK_ERROR_DEVICE_LOST"
            self.assertEqual(self.inspect(self.base+self.record+[submit]), [])


if __name__ == "__main__":
    unittest.main()
