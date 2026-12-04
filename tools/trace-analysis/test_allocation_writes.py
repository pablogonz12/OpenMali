# SPDX-License-Identifier: MIT
import unittest
from allocation_writes import audit


class AuditTest(unittest.TestCase):
    def test_aliases_and_candidates(self):
        def event(i, name, **args):
            return {"index": i, "function": {"name": name, "args": args}}
        rows = [
            event(1, "vkBindBufferMemory", buffer=10, memory=1, memoryOffset=0),
            event(2, "vkBindBufferMemory", buffer=11, memory=1, memoryOffset=64),
            event(3, "vkBindBufferMemory", buffer=12, memory=2, memoryOffset=0),
            event(4, "vkBindImageMemory", image=20, memory=1, memoryOffset=128),
            event(5, "vkCmdCopyBufferToImage", srcBuffer=10, dstImage=21),
            event(6, "vkCmdCopyBuffer2", pCopyBufferInfo={"srcBuffer": 12, "dstBuffer": 11}),
            event(7, "vkCmdCopyBufferToImage", srcBuffer=12, dstImage=20),
            event(8, "vkUpdateDescriptorSets", pDescriptorWrites=[
                {"descriptorType": "VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER", "pBufferInfo": [{"buffer": 10}]},
                {"descriptorType": "VK_DESCRIPTOR_TYPE_STORAGE_BUFFER", "pBufferInfo": [{"buffer": 11}, {"buffer": 12}]}]),
            event(9, "vkCreateDescriptorUpdateTemplate", pDescriptorUpdateTemplate=2,
                  pCreateInfo={"pDescriptorUpdateEntries": [{"descriptorType": "VK_DESCRIPTOR_TYPE_STORAGE_BUFFER"}]}),
            event(10, "vkUpdateDescriptorSetWithTemplate", descriptorUpdateTemplate=2,
                  pData={"bufferInfos": [{"buffer": 10}]}),
            event(11, "FillMemoryCommand", memory_id=1),
            event(12, "FillMemoryCommand", memory_id=2),
            event(13, "vkBindBufferMemory2", pBindInfos=[]),
        ]
        result = audit(rows, 1)
        self.assertEqual([r["object"] for r in result["bindings"]], [10, 11, 20])
        self.assertEqual([r["event"] for r in result["candidates"]], [6, 7, 8, 10])
        self.assertEqual(result["mapped_fill_events"], 1)
        self.assertEqual(result["limitations"], ["unsupported form: vkBindBufferMemory2"])
        self.assertEqual(result["gpu_operation_counts"]["vkCmdCopyBufferToImage"], 2)

    def test_unknown_template(self):
        row = {"index": 1, "function": {"name": "vkUpdateDescriptorSetWithTemplate",
               "args": {"descriptorUpdateTemplate": 99}}}
        self.assertEqual(audit([row], 1)["limitations"], ["missing descriptor template"])


if __name__ == "__main__":
    unittest.main()
