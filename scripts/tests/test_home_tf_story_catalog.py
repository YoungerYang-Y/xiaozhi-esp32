"""Host unit tests for pure HOME TF story catalog, matching, ID3v2, downmix, and cap logic."""

import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]

TEST_SOURCE = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "home_tf_story_catalog.h"

int main() {
    // 1. Entry skip and MP3 extension checks.
    assert(HomeTfShouldSkipEntry(""));
    assert(HomeTfShouldSkipEntry("."));
    assert(HomeTfShouldSkipEntry(".."));
    assert(HomeTfShouldSkipEntry(".Trash"));
    assert(HomeTfShouldSkipEntry(".DS_Store"));
    assert(HomeTfShouldSkipEntry("System Volume Information"));
    assert(HomeTfShouldSkipEntry("SYSTEM VOLUME INFORMATION"));
    assert(!HomeTfShouldSkipEntry("儿童绘本故事"));
    assert(!HomeTfShouldSkipEntry("格子酱姐姐"));

    assert(HomeTfIsMp3Filename("story.mp3"));
    assert(HomeTfIsMp3Filename("STORY.MP3"));
    assert(HomeTfIsMp3Filename("小猪佩奇绘本故事《冰淇淋》.Mp3"));
    assert(!HomeTfIsMp3Filename(".mp3"));
    assert(!HomeTfIsMp3Filename("readme.txt"));
    assert(!HomeTfIsMp3Filename("story.mp3.bak"));

    // 2. Normalization, depth limit (4 subdirs allowed, 5th rejected), path length limit (240 B).
    {
        HomeTfTrackEntry entry;
        assert(HomeTfNormalizeTrack(
            "儿童绘本故事/格子酱姐姐/小猪佩奇绘本故事《乔治的赛车》.mp3", entry));
        assert(entry.relative_path ==
               "儿童绘本故事/格子酱姐姐/小猪佩奇绘本故事《乔治的赛车》.mp3");
        assert(entry.category == "格子酱姐姐");
        assert(entry.title == "小猪佩奇绘本故事《乔治的赛车》");

        assert(HomeTfNormalizeTrack("/摇篮曲.mp3", entry));
        assert(entry.relative_path == "摇篮曲.mp3");
        assert(entry.category == "根目录");
        assert(entry.title == "摇篮曲");

        // 4 subdirectories (4 slashes) -> allowed.
        assert(HomeTfNormalizeTrack("d1/d2/d3/d4/ok.mp3", entry));
        assert(entry.category == "d4");
        assert(entry.title == "ok");

        // 5 subdirectories (5 slashes) -> rejected.
        assert(!HomeTfNormalizeTrack("d1/d2/d3/d4/d5/deep.mp3", entry));
        assert(!HomeTfNormalizeTrack("d1/.hidden/a.mp3", entry));
        assert(!HomeTfNormalizeTrack("System Volume Information/b.mp3", entry));
        assert(!HomeTfNormalizeTrack("d1/../a.mp3", entry));
        assert(!HomeTfNormalizeTrack("readme.txt", entry));

        std::string exact_240(236, 'a');
        exact_240 += ".mp3";
        assert(exact_240.size() == 240);
        assert(HomeTfNormalizeTrack(exact_240, entry));

        std::string too_long_241(237, 'a');
        too_long_241 += ".mp3";
        assert(too_long_241.size() == 241);
        assert(!HomeTfNormalizeTrack(too_long_241, entry));
    }

    // 3. Sorting and 500-track cap.
    std::vector<HomeTfTrackEntry> peppa;
    const char* raw_paths[] = {
        "儿童绘本故事/格子酱姐姐/小猪佩奇绘本故事《瘦腿先生》.mp3",
        "儿童绘本故事/格子酱姐姐/小猪佩奇绘本故事《乔治的赛车》.mp3",
        "儿童绘本故事/格子酱姐姐/小猪佩奇绘本故事《冰淇淋》.mp3",
        "儿童绘本故事/格子酱姐姐/小猪佩奇绘本故事《佩奇和家人一起去游泳》.mp3",
        "儿童绘本故事/格子酱姐姐/小猪佩奇绘本故事《更大的汽车》.mp3",
        "儿童绘本故事/格子酱姐姐/小猪佩奇绘本故事《冰淇淋》.mp3",  // duplicate
    };
    for (const char* p : raw_paths) {
        HomeTfTrackEntry e;
        assert(HomeTfNormalizeTrack(p, e));
        peppa.push_back(std::move(e));
    }
    HomeTfSortAndCapTracks(peppa);
    assert(peppa.size() == 5);
    for (size_t i = 1; i < peppa.size(); ++i) {
        assert(peppa[i - 1].relative_path < peppa[i].relative_path);
    }

    {
        std::vector<HomeTfTrackEntry> many;
        for (int i = 0; i < 520; ++i) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "story_%03d.mp3", i);
            HomeTfTrackEntry e;
            assert(HomeTfNormalizeTrack(buf, e));
            many.push_back(std::move(e));
        }
        HomeTfSortAndCapTracks(many);
        assert(many.size() == 500);
        assert(many.front().relative_path == "story_000.mp3");
        assert(many.back().relative_path == "story_499.mp3");
    }

    // 4. Filter indices.
    {
        auto all = HomeTfFilterTrackIndices(peppa, "");
        assert(all.size() == 5);
        auto ice = HomeTfFilterTrackIndices(peppa, "冰淇淋");
        assert(ice.size() == 1);
        assert(peppa[ice[0]].title.find("冰淇淋") != std::string::npos);

        std::vector<HomeTfTrackEntry> ascii;
        HomeTfTrackEntry e;
        assert(HomeTfNormalizeTrack("English/Peppa_Story.MP3", e));
        ascii.push_back(e);
        auto hit = HomeTfFilterTrackIndices(ascii, "peppa");
        assert(hit.size() == 1 && hit[0] == 0);
    }

    // 5. Resume resolution (empty, unfinished, finished, wrap, deleted mid, deleted tail).
    {
        assert(HomeTfResolveResumeIndex(peppa, "", false) == 0);
        assert(HomeTfResolveResumeIndex(peppa, peppa[1].relative_path, false) == 1);
        assert(HomeTfResolveResumeIndex(peppa, peppa[1].relative_path, true) == 2);
        assert(HomeTfResolveResumeIndex(peppa, peppa[4].relative_path, true) == 0);

        std::vector<HomeTfTrackEntry> ac;
        HomeTfTrackEntry a, c;
        assert(HomeTfNormalizeTrack("儿童绘本故事/格子酱姐姐/A.mp3", a));
        assert(HomeTfNormalizeTrack("儿童绘本故事/格子酱姐姐/C.mp3", c));
        ac = {a, c};
        HomeTfSortAndCapTracks(ac);
        assert(HomeTfResolveResumeIndex(ac, "儿童绘本故事/格子酱姐姐/B.mp3", false) == 1);
        assert(HomeTfResolveResumeIndex(ac, "儿童绘本故事/格子酱姐姐/Z.mp3", true) == 0);
    }

    // 6. Play request resolution (storage states, explicit index, fuzzy query, next/previous).
    {
        auto usb = HomeTfResolvePlayRequest(HomeTfStorageState::UsbBusy, peppa, -1, "冰淇淋",
                                            "play", -1, "", false);
        assert(!usb.ok && std::string(usb.reason) == "usb_busy");

        auto absent = HomeTfResolvePlayRequest(HomeTfStorageState::Absent, peppa, -1, "", "play",
                                               -1, "", false);
        assert(!absent.ok && std::string(absent.reason) == "no_tracks");

        auto empty = HomeTfResolvePlayRequest(HomeTfStorageState::Local, {}, -1, "", "play", -1, "",
                                              false);
        assert(!empty.ok && std::string(empty.reason) == "no_tracks");

        auto by_idx = HomeTfResolvePlayRequest(HomeTfStorageState::Local, peppa, 3, "", "play", -1,
                                               "", false);
        assert(by_idx.ok && by_idx.index == 3);

        auto bad_idx = HomeTfResolvePlayRequest(HomeTfStorageState::Local, peppa, 999, "", "play",
                                                -1, "", false);
        assert(!bad_idx.ok && std::string(bad_idx.reason) == "invalid_index");

        auto neg_idx = HomeTfResolvePlayRequest(HomeTfStorageState::Local, peppa, -2, "", "play",
                                                -1, "", false);
        assert(!neg_idx.ok && std::string(neg_idx.reason) == "invalid_index");

        auto q_sub = HomeTfResolvePlayRequest(HomeTfStorageState::Local, peppa, -1, "冰淇淋",
                                              "play", -1, "", false);
        assert(q_sub.ok && peppa[q_sub.index].title.find("冰淇淋") != std::string::npos);

        auto q_fuzzy = HomeTfResolvePlayRequest(HomeTfStorageState::Local, peppa, -1,
                                                "小猪佩奇冰淇淋", "play", -1, "", false);
        assert(q_fuzzy.ok && peppa[q_fuzzy.index].title.find("冰淇淋") != std::string::npos);

        auto q_car = HomeTfResolvePlayRequest(HomeTfStorageState::Local, peppa, -1, "乔治赛车",
                                              "play", -1, "", false);
        assert(q_car.ok && peppa[q_car.index].title.find("乔治的赛车") != std::string::npos);

        // Spoken conversational affixes ("讲冰淇淋的故事", "冰淇淋的故事", "佩奇去游泳的故事")
        auto q_spoken_ice = HomeTfResolvePlayRequest(HomeTfStorageState::Local, peppa, -1,
                                                     "讲冰淇淋的故事", "play", -1, "", false);
        assert(q_spoken_ice.ok && peppa[q_spoken_ice.index].title.find("冰淇淋") != std::string::npos);

        auto q_suffix_ice = HomeTfResolvePlayRequest(HomeTfStorageState::Local, peppa, -1,
                                                     "冰淇淋的故事", "play", -1, "", false);
        assert(q_suffix_ice.ok && peppa[q_suffix_ice.index].title.find("冰淇淋") != std::string::npos);

        auto q_spoken_swim = HomeTfResolvePlayRequest(HomeTfStorageState::Local, peppa, -1,
                                                      "佩奇去游泳的故事", "play", -1, "", false);
        assert(q_spoken_swim.ok && peppa[q_spoken_swim.index].title.find("游泳") != std::string::npos);

        // Generic story phrases without a specific title fall back to resume index
        auto q_generic_book = HomeTfResolvePlayRequest(HomeTfStorageState::Local, peppa, -1,
                                                       "绘本故事", "play", -1,
                                                       peppa[1].relative_path, true);
        assert(q_generic_book.ok && q_generic_book.index == 2);

        auto q_generic_cont = HomeTfResolvePlayRequest(HomeTfStorageState::Local, peppa, -1,
                                                       "继续讲故事", "play", -1,
                                                       peppa[3].relative_path, false);
        assert(q_generic_cont.ok && q_generic_cont.index == 3);

        auto q_miss = HomeTfResolvePlayRequest(HomeTfStorageState::Local, peppa, -1,
                                               "不存在的故事名", "play", -1, "", false);
        assert(!q_miss.ok && std::string(q_miss.reason) == "not_found");

        auto next_wrap = HomeTfResolvePlayRequest(HomeTfStorageState::Local, peppa, -1, "", "next",
                                                  4, "", false);
        assert(next_wrap.ok && next_wrap.index == 0);

        auto prev_wrap = HomeTfResolvePlayRequest(HomeTfStorageState::Local, peppa, -1, "",
                                                  "previous", 0, "", false);
        assert(prev_wrap.ok && prev_wrap.index == 4);

        auto resume_done = HomeTfResolvePlayRequest(HomeTfStorageState::Local, peppa, -1, "",
                                                    "resume", -1, peppa[1].relative_path, true);
        assert(resume_done.ok && resume_done.index == 2);

        auto resume_undone = HomeTfResolvePlayRequest(HomeTfStorageState::Local, peppa, -1, "",
                                                      "resume", -1, peppa[1].relative_path, false);
        assert(resume_undone.ok && resume_undone.index == 1);
    }

    // 7. ID3v2 header skip calculation.
    {
        // Size = 262144 (0x40000 -> synchsafe bytes: 0x00, 0x10, 0x00, 0x00)
        uint8_t hdr_cover[10] = {'I', 'D', '3', 3, 0, 0x00, 0x00, 0x10, 0x00, 0x00};
        assert(HomeTfParseId3v2SkipBytes(hdr_cover) == 10u + 262144u);

        // With footer flag (0x10) and size 128 (0x00, 0x00, 0x01, 0x00)
        uint8_t hdr_footer[10] = {'I', 'D', '3', 4, 0, 0x10, 0x00, 0x00, 0x01, 0x00};
        assert(HomeTfParseId3v2SkipBytes(hdr_footer) == 10u + 128u + 10u);

        // Not ID3 (MP3 frame sync)
        uint8_t mp3_sync[10] = {0xFF, 0xFB, 0x90, 0x64, 0, 0, 0, 0, 0, 0};
        assert(HomeTfParseId3v2SkipBytes(mp3_sync) == 0u);

        // Invalid synchsafe MSB set
        uint8_t bad_sync[10] = {'I', 'D', '3', 3, 0, 0, 0, 0x80, 0, 0};
        assert(HomeTfParseId3v2SkipBytes(bad_sync) == 0u);
    }

    // 8. Stereo-to-mono downmix without overflow.
    {
        const int16_t stereo[8] = {1000, -1000, 32767, 32767, -32768, -32768, 100, 200};
        int16_t mono[4] = {};
        HomeTfDownmixStereoToMono(stereo, 4, mono);
        assert(mono[0] == 0);
        assert(mono[1] == 32767);
        assert(mono[2] == -32768);
        assert(mono[3] == 150);
    }

    // 9. Gentle session cap (3 episodes / 30 min) and 45 min single-track ceiling.
    {
        assert(!HomeTfShouldStopAtEpisodeEnd(1, 10ULL * 60 * 1000));
        assert(!HomeTfShouldStopAtEpisodeEnd(2, 29ULL * 60 * 1000));
        assert(HomeTfShouldStopAtEpisodeEnd(3, 10ULL * 60 * 1000));
        assert(HomeTfShouldStopAtEpisodeEnd(2, 30ULL * 60 * 1000));
        assert(HomeTfShouldStopAtEpisodeEnd(2, 32ULL * 60 * 1000));

        assert(!HomeTfExceedsSingleTrackCeiling(45ULL * 60 * 1000 - 1));
        assert(HomeTfExceedsSingleTrackCeiling(45ULL * 60 * 1000));
    }

    return 0;
}
'''


class HomeTfStoryCatalogTests(unittest.TestCase):
    def test_catalog_matching_resume_id3_downmix_and_caps(self):
        compiler = shlex.split(os.environ.get("CXX", "c++"))
        if not compiler or not shutil.which(compiler[0]):
            self.skipTest("requires a host C++ compiler")
        with tempfile.TemporaryDirectory() as folder:
            base = Path(folder)
            src = base / "catalog_test.cc"
            exe = base / "catalog_test"
            src.write_text(TEST_SOURCE, encoding="utf-8")
            compiled = subprocess.run(
                compiler + ["-std=c++17", "-fsanitize=undefined",
                            "-fno-sanitize-recover=undefined",
                            "-I", str(ROOT / "main"), str(src), "-o", str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(compiled.returncode, 0, compiled.stderr)
            ran = subprocess.run([str(exe)], capture_output=True, text=True, timeout=10)
            self.assertEqual(ran.returncode, 0, ran.stderr)


if __name__ == "__main__":
    unittest.main()
