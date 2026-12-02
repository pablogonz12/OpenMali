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


if __name__ == "__main__":
    unittest.main()
