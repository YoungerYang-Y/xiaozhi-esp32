"""Compile the production log ring against a NOR flash boundary simulator."""

import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]

FLASH = r'''
#include "home_local_log_store.h"
#include <algorithm>
#include <cassert>
#include <cstring>
#include <string>
#include <vector>
using home_log::Store;
struct Flash : home_log::Flash {
    std::vector<uint8_t> bytes = std::vector<uint8_t>(Store::kCapacity, 255);
    int fail_after = -1;
    int erase_cut = -1;
    bool read_ok = true;
    size_t erased = 0;
    bool Read(size_t off, void* data, size_t len) override {
        assert(off + len <= bytes.size()); if(!read_ok) return false;
        memcpy(data, bytes.data()+off, len); return true;
    }
    bool Write(size_t off, const void* data, size_t len) override {
        assert(off + len <= bytes.size());
        auto p=static_cast<const uint8_t*>(data);
        for(size_t i=0; i<len; ++i) {
            if(fail_after==0) return false;
            if(fail_after>0) --fail_after;
            assert((bytes[off+i] & p[i]) == p[i]); bytes[off+i] &= p[i];
        }
        return true;
    }
    bool Erase(size_t off, size_t len) override {
        assert(off%4096==0 && len%4096==0 && off+len<=bytes.size());
        ++erased;
        size_t actual=erase_cut<0?len:std::min(len,size_t(erase_cut));
        std::fill(bytes.begin()+off,bytes.begin()+off+actual,255);
        return actual==len;
    }
};
std::string Snapshot(Store& store) {
    std::vector<char> data(Store::kCapacity); size_t size=0;
    assert(store.Snapshot(data.data(), data.size(), size));
    return {data.data(), size};
}
'''


class HomeLocalLogStoreTests(unittest.TestCase):
    def run_cpp(self, body):
        self.assertTrue((ROOT / "main/home_local_log_store.cc").exists(),
                        "HOME persistent ring has not been implemented")
        compiler = shlex.split(os.environ.get("CXX", "c++"))
        if not compiler or not shutil.which(compiler[0]):
            self.skipTest("requires a host C++ compiler")
        with tempfile.TemporaryDirectory() as folder:
            base = Path(folder)
            (base / "test.cc").write_text(FLASH + "\nint main() {\n" + body + "\n}")
            result = subprocess.run(compiler + ["-std=c++17", "-Wall", "-Wextra", "-Werror",
                "-I", str(ROOT / "main"), str(base / "test.cc"),
                str(ROOT / "main/home_local_log_store.cc"), "-o", str(base / "test")],
                capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            result = subprocess.run([str(base / "test")], capture_output=True, text=True, timeout=20)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_committed_records_survive_restart_without_erasure(self):
        self.run_cpp(r'''
        Flash flash; Store store(flash); assert(store.Open());
        assert(store.Append(R"({"event":"boot"})"));
        assert(store.Append(R"({"text":"你好小妹妹"})"));
        const auto expected=Snapshot(store); assert(flash.erased==1);
        Store reboot(flash); assert(reboot.Open());
        assert(Snapshot(reboot)==expected && flash.erased==1);
        assert(reboot.Append("{}")); assert(flash.erased==1);
        assert(Snapshot(reboot)==expected+"{}\n");
        ''')

    def test_full_partition_rotates_whole_oldest_segments_and_snapshot_stays_complete(self):
        self.run_cpp(r'''
        Flash flash; Store store(flash); assert(store.Open());
        std::string line(Store::kMaxRecord,'x');
        // Exactly 15 maximum-size records fit each 64KiB segment.
        for(int i=0;i<240;++i) { line.replace(0,6,std::to_string(100000+i)); assert(store.Append(line)); }
        assert(flash.erased==16); const auto frozen=Snapshot(store);
        assert(frozen.find("100000")==0 && frozen.size()==240*(line.size()+1));
        line.replace(0,6,"100240"); assert(store.Append(line));
        const auto after=Snapshot(store);
        assert(flash.erased==17 && after.find("100015")==0);
        assert(after.find("100000")==std::string::npos && after.find("100240")!=std::string::npos);
        assert(frozen.find("100000")==0); // exporter-owned copy survives rotation
        Store reboot(flash); assert(reboot.Open()); assert(Snapshot(reboot)==after);
        ''')

    def test_every_torn_payload_and_commit_header_preserves_prior_records(self):
        self.run_cpp(r'''
        Flash initial; Store first(initial); assert(first.Open()); assert(first.Append("{\"old\":1}"));
        const auto baseline=Snapshot(first);
        for(int cut=0;cut<60;++cut) {
            Flash flash=initial; Store before(flash); assert(before.Open());
            flash.fail_after=cut; const std::string next(48,'n'); bool written=before.Append(next);
            flash.fail_after=-1; const auto erases=flash.erased;
            Store reboot(flash); assert(reboot.Open());
            auto recovered=Snapshot(reboot);
            assert(recovered==baseline+(written?next+"\n":""));
            assert(flash.erased==erases); // mounting cannot erase the bad tail
            assert(reboot.Append("{}")); assert(Snapshot(reboot)==recovered+"{}\n");
        }
        ''')

    def test_corrupt_tail_bounds_unknown_media_and_read_failure(self):
        self.run_cpp(r'''
        Flash flash; Store store(flash); assert(store.Open()); assert(store.Append("first"));
        assert(store.Append("second"));
        const auto second=Store::kSegmentHeader+((Store::kRecordHeader+5+3)&~size_t(3));
        flash.bytes[second+Store::kRecordHeader]^=1;
        const auto erases=flash.erased; Store reboot(flash); assert(reboot.Open());
        assert(reboot.RecoveredTails()==1 && Snapshot(reboot)=="first\n");
        assert(flash.erased==erases); assert(reboot.Append("third"));
        assert(Snapshot(reboot)=="first\nthird\n");
        char small[4]; size_t size=99; assert(!reboot.Snapshot(small,sizeof(small),size) && size==0);
        assert(!reboot.Append("")); assert(!reboot.Append(std::string(Store::kMaxRecord+1,'x')));
        assert(!reboot.Append("bad\nline"));
        Flash unknown; unknown.bytes[300]=0; Store reject(unknown);
        assert(!reject.Open() && unknown.erased==0 && !reject.Append("{}"));
        // A torn first segment header is preserved, rather than guessed/formatted.
        Flash torn; torn.fail_after=9; Store cold(torn); assert(cold.Open()); assert(!cold.Append("{}"));
        torn.fail_after=-1; Store cold_reboot(torn); assert(!cold_reboot.Open());
        assert(torn.erased==1);
        ''')

    def test_power_cut_during_rotation_header_or_erase_preserves_other_segments(self):
        self.run_cpp(r'''
        Flash initial; Store first(initial); assert(first.Open());
        std::string line(Store::kMaxRecord,'x');
        for(int i=0;i<15;++i) assert(first.Append(line));
        const auto baseline=Snapshot(first);
        for(int cut=0;cut<32;++cut) {
            Flash flash=initial; Store before(flash); assert(before.Open());
            flash.fail_after=cut; assert(!before.Append(line)); flash.fail_after=-1;
            Store reboot(flash); assert(reboot.Open()); assert(Snapshot(reboot)==baseline);
            assert(reboot.Append(line)); assert(Snapshot(reboot)==baseline+line+"\n");
        }
        Flash flash=initial; Store full(flash); assert(full.Open());
        for(int i=15;i<240;++i) assert(full.Append(line));
        flash.erase_cut=32768; assert(!full.Append(line));
        // Rotation already selected the oldest complete segment for eviction;
        // a failed erase cannot expose its partially erased records in exports.
        assert(Snapshot(full).size()==225*(line.size()+1));
        flash.erase_cut=-1; Store reboot(flash); assert(reboot.Open());
        assert(reboot.InvalidSegments()==1 && Snapshot(reboot).size()==225*(line.size()+1));
        assert(reboot.Append(line)); assert(Snapshot(reboot).size()==226*(line.size()+1));
        ''')

    def test_read_errors_never_trigger_erases_and_crc_is_standard(self):
        self.run_cpp(r'''
        assert(home_log::Crc32("123456789",9)==0xcbf43926u);
        assert(home_log::Crc32("6789",4,home_log::Crc32("12345",5))==0xcbf43926u);
        Flash flash; flash.read_ok=false; Store failed(flash);
        assert(!failed.Open() && flash.erased==0);
        flash.read_ok=true; Store store(flash); assert(store.Open()); assert(store.Append("{}"));
        flash.read_ok=false; char output[32]; size_t size=99;
        assert(!store.Snapshot(output,sizeof(output),size) && size==0 && flash.erased==1);
        ''')


if __name__ == "__main__":
    unittest.main()
