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
            submit()
            emit("vkResetCommandBuffer", commandBuffer=3)
            submit()
            trace.write_text("\n".join(map(json.dumps, rows)))
            result = list(inspect(trace, 10, 12, 99))
            self.assertEqual(len(result), 1)
            self.assertEqual(result[0]["buffer_offset"], 192)
            self.assertEqual(result[0]["vec4"], (0.5, 0.25, 0.75, 1))
            self.assertEqual(list(inspect(trace, 10, 13, 99)), [])
            self.assertEqual(list(inspect(trace, 10, 12, 100)), [])

            rows[9]["function"]["args"]["pData"]["bufferInfos"][0]["range"] = 79
            trace.write_text("\n".join(map(json.dumps, rows)))
            with self.assertRaisesRegex(ValueError, "range"):
                list(inspect(trace, 10, 12, 99))


if __name__ == "__main__":
    unittest.main()
