// A folder of samples loaded from a card in memory (firmware_host.h) by the sample browser: into a kit, a row for each
// drum (LOAD ALL, SampleBrowser::importFolderAsKit()), and into a synth's oscillator, a zone for each note
// (MULTISAMPLES, SampleBrowser::importFolderAsMultisamples()). The browser is opened on the sound's first oscillator as
// its FILE opens it, and reads the folder from the card through the firmware's own file system and WAV reader.
#include "CppUTest/TestHarness.h"
#include "dsp/fft/fft_config_manager.h"
#include "firmware_host.h"
#include "gui/ui/browser/sample_browser.h"
#include "gui/ui/qwerty_ui.h"
#include "gui/ui/sound_editor.h"
#include "gui/views/instrument_clip_view.h"
#include "instruments.h"
#include "memory/general_memory_allocator.h"
#include "model/sample/sample.h"
#include "storage/audio/audio_file_manager.h"
#include "storage/multi_range/multisample_range.h"
#include <array>
#include <cmath>
#include <cstring>
#include <memory>
#include <numbers>
#include <string>
#include <vector>

extern "C" {
#include "ff.h"
}

// The FFTs set up for each size, which pitch detection sets up the first time it runs and the firmware keeps
// (dsp/fft/fft_config_manager.cpp).
namespace FFTConfigManager { // NOLINT(readability-identifier-naming): the firmware's name
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables,cppcoreguidelines-avoid-c-arrays)
extern ne10_fft_r2c_cfg_int32_t configs[14];
} // namespace FFTConfigManager

namespace {

// The browser's cursor, which only the browser moves.
struct BrowserCursor : Browser {
	static int32_t& selected() { return fileIndexSelected; }
};

constexpr uint32_t kWavFrames = 11025; // a quarter of a second
constexpr uint32_t kWavDataBytes = kWavFrames * 2;

// A file for a test to write, playing a sine of this many frames to a cycle: 100 is 441 Hz, A4.
struct Wav {
	// NOLINTNEXTLINE(google-explicit-constructor): a list of names writes files at the one pitch
	Wav(char const* name, uint32_t period = 100) : name{name}, period{period} {}
	char const* name;
	uint32_t period;
};

// A mono 16-bit WAV at 44.1 kHz, fading out, as a drum hit or a note might.
void writeWav(std::string const& path, uint32_t period) {
	std::vector<uint8_t> wav(44 + kWavDataBytes);
	auto put = [&](size_t at, uint32_t value, int32_t bytes) {
		for (int32_t b = 0; b < bytes; b++) {
			wav[at + b] = (value >> (8 * b)) & 0xFF;
		}
	};
	memcpy(&wav[0], "RIFF", 4);
	put(4, 36 + kWavDataBytes, 4);
	memcpy(&wav[8], "WAVEfmt ", 8);
	put(16, 16, 4);
	put(20, 1, 2); // PCM
	put(22, 1, 2); // mono
	put(24, 44100, 4);
	put(28, 44100 * 2, 4);
	put(32, 2, 2);
	put(34, 16, 2);
	memcpy(&wav[36], "data", 4);
	put(40, kWavDataBytes, 4);
	for (uint32_t i = 0; i < kWavFrames; i++) {
		double level = 16000.0 * (kWavFrames - i) / kWavFrames;
		double value = level * std::sin(2 * std::numbers::pi * i / period);
		put(44 + i * 2, static_cast<uint16_t>(static_cast<int16_t>(value)), 2);
	}

	FIL file;
	CHECK_EQUAL(FR_OK, f_open(&file, path.c_str(), FA_WRITE | FA_CREATE_ALWAYS));
	UINT written = 0;
	CHECK_EQUAL(FR_OK, f_write(&file, wav.data(), wav.size(), &written));
	CHECK_EQUAL(wav.size(), written);
	CHECK_EQUAL(FR_OK, f_close(&file));
}

// The note pitch detection should hear in writeWav()'s file of `period`.
float noteOfPeriod(uint32_t period) {
	return 69 + (12 * std::log2(44100.0f / static_cast<float>(period) / 440));
}

// Puts each file in SAMPLES/<folder> on the card.
void writeFolder(char const* folder, std::vector<Wav> const& files) {
	FRESULT made = f_mkdir("SAMPLES");
	CHECK(made == FR_OK || made == FR_EXIST);
	std::string dir = std::string("SAMPLES/") + folder;
	CHECK_EQUAL(FR_OK, f_mkdir(dir.c_str()));
	for (Wav const& file : files) {
		writeWav(dir + "/" + file.name, file.period);
	}
}

SoundDrum* drumNamed(Kit& kit, char const* name) {
	for (Drum* drum = kit.firstDrum; drum != nullptr; drum = drum->next) {
		if (drum->drumName == name) {
			return static_cast<SoundDrum*>(drum);
		}
	}
	FAIL((std::string("No row named ") + name).c_str());
	return nullptr;
}

int32_t numDrums(Kit& kit) {
	int32_t count = 0;
	for (Drum* drum = kit.firstDrum; drum != nullptr; drum = drum->next) {
		count++;
	}
	return count;
}

MultisampleRange& zoneOf(SoundDrum& drum) {
	CHECK(drum.sources[0].hasMultisampleRanges());
	CHECK_EQUAL(1, drum.sources[0].ranges.getNumElements());
	return *static_cast<MultisampleRange*>(drum.sources[0].ranges.getElement(0));
}

// The name of the file a slot of a zone plays, or "" for none.
std::string fileInSlot(MultisampleRange& zone, uint8_t slot) {
	SampleHolderForVoice* holder = zone.getVariantHolder(slot);
	if (holder == nullptr || holder->audioFile == nullptr) {
		return "";
	}
	return getFileNameFromEndOfPath(holder->filePath.get());
}

} // namespace

// Each test's song is the instruments' song, whose kit's drum or synth opens the browser on its first oscillator, as
// its FILE does. The card goes in before and comes out after, and what the load read in leaves memory with the song.
class FolderImport : public Utest {
public:
	std::unique_ptr<Instruments> world{};

	void setup() override {
		firmware_host::insertBlankCard();
		CHECK(StorageManager::initSD() == Error::NONE);
		world = std::make_unique<Instruments>();
	}

	// Opens the browser on `sound`'s first oscillator, from `clip`'s view, in SAMPLES, its cursor on `folder`.
	void openBrowser(Sound& sound, ParamManagerForTimeline& params, Clip& clip, char const* folder) const {
		world->song->setCurrentClip(&clip);
		setRootUILowLevel(&instrumentClipView);
		soundEditor.currentSound = &sound;
		soundEditor.currentModControllable = &sound;
		soundEditor.currentParamManager = &params;
		soundEditor.currentSourceIndex = 0;
		soundEditor.currentSource = &sound.sources[0];
		CHECK(soundEditor.currentSource->getOrCreateFirstRange() != nullptr);
		soundEditor.setCurrentMultiRange(0);

		CHECK(openUI(&sampleBrowser));
		STRCMP_EQUAL("SAMPLES", Browser::currentDir.get());
		BrowserCursor::selected() = -1;
		for (int32_t i = 0; i < Browser::fileItems.getNumElements(); i++) {
			auto* item = static_cast<FileItem*>(Browser::fileItems.getElementAddress(i));
			if (item->isFolder && strcmp(item->filename.get(), folder) == 0) {
				BrowserCursor::selected() = i;
			}
		}
		CHECK(BrowserCursor::selected() >= 0);
		firmware_host::shownError() = Error::NONE;
	}

	// Checks a load went through: no error, its animation gone, the browser closed. The card then reads the clusters
	// each sample starts with, which the load queued, as it does between the audio routine's renders.
	static void loaded(bool succeeded) {
		CHECK(succeeded);
		CHECK(firmware_host::shownError() == Error::NONE);
		CHECK_FALSE(firmware_host::loadingAnimationShowing());
		CHECK(getCurrentUI() == &instrumentClipView);

		for (int32_t pass = 0; pass < 100 && !audioFileManager.loadingQueue.empty(); pass++) {
			audioFileManager.loadAnyEnqueuedClusters();
		}
		CHECK(audioFileManager.loadingQueue.empty());
		audioFileManager.loadAnyEnqueuedClusters(); // and finishes the last of them
	}

	void teardown() override {
		soundEditor.currentSound = nullptr;
		soundEditor.currentModControllable = nullptr;
		soundEditor.currentParamManager = nullptr;
		soundEditor.currentSource = nullptr;
		soundEditor.currentMultiRange = nullptr;
		world->song->setCurrentClip(nullptr);
		world.reset();
		firmware_host::showNoUI();

		// The samples the load read, which nothing plays now the song is gone
		for (int32_t e = audioFileManager.audioFiles.getNumElements() - 1; e >= 0; e--) {
			auto* file = static_cast<AudioFile*>(audioFileManager.audioFiles.getElement(e));
			CHECK_EQUAL(0, file->numReasonsToBeLoaded);
			audioFileManager.deleteUnusedAudioFileFromMemory(*file, e);
		}
		// What the firmware keeps for the next load, which isn't the test's to leave: where the browser was and the
		// name it showed, the last file loaded, the storage of the list of samples and of the card's read queue, and
		// the FFT pitch detection set up
		Browser::currentDir.clear();
		QwertyUI::enteredText.clear();
		sampleBrowser.lastFilePathLoaded.clear();
		audioFileManager.audioFiles.empty();
		audioFileManager.loadingQueue = ClusterPriorityQueue{};
		for (auto& config : FFTConfigManager::configs) {
			GeneralMemoryAllocator::get().dealloc(config);
			config = nullptr;
		}
		firmware_host::ejectCard();
	}
};

// Into the kit, from its drum's oscillator: LOAD ALL.
TEST_GROUP_BASE(KitFolderImport,
                FolderImport){void loadAll(char const* folder) const {world->kit->selectedDrum = world->drum;
openBrowser(*world->drum, world->row->paramManager, *world->kit_clip, folder);
loaded(sampleBrowser.importFolderAsKit());
}
}
;

// Into the synth's oscillator: MULTISAMPLES.
TEST_GROUP_BASE(SynthFolderImport, FolderImport){void loadMultisamples(char const* folder) const {
    openBrowser(*world->synth, world->synth_clip->paramManager, *world->synth_clip, folder);
loaded(sampleBrowser.importFolderAsMultisamples());
}

// The synth's zones, lowest note first.
[[nodiscard]] std::vector<MultisampleRange*> zones() const {
	Source& source = world->synth->sources[0];
	CHECK(source.oscType == OscType::SAMPLE);
	std::vector<MultisampleRange*> found;
	for (int32_t z = 0; z < source.ranges.getNumElements(); z++) {
		found.push_back(static_cast<MultisampleRange*>(source.ranges.getElement(z)));
	}
	return found;
}
}
;

TEST(KitFolderImport, ADrumsTakesLoadIntoOneRowsVariants) {
	writeFolder("TAKES", {"Kick_vel40.wav", "Kick_vel100.wav", "Snare_rr1.wav", "Snare_rr2.wav", "Snare_rr3.wav",
	                      "Tom1.wav", "Tom2.wav"});
	loadAll("TAKES");

	CHECK_EQUAL(4, numDrums(*world->kit));

	// Two velocity layers, split halfway between their tags
	MultisampleRange& kick = zoneOf(*drumNamed(*world->kit, "Kick"));
	CHECK_EQUAL(1, kick.rrCount);
	CHECK(kick.rrMode == MultisampleRange::RRMode::Velocity);
	for (uint8_t slot = 0; slot <= 1; slot++) {
		const bool soft = fileInSlot(kick, slot) == "Kick_vel40.wav";
		CHECK(soft || fileInSlot(kick, slot) == "Kick_vel100.wav");
		CHECK_EQUAL(soft ? 1 : 71, kick.getVelocityRangeMin(slot));
		CHECK_EQUAL(soft ? 70 : 127, kick.getVelocityRangeMax(slot));
	}

	// Three takes, cycled in order
	MultisampleRange& snare = zoneOf(*drumNamed(*world->kit, "Snare"));
	CHECK_EQUAL(2, snare.rrCount);
	CHECK(snare.rrMode == MultisampleRange::RRMode::Cycle);
	STRCMP_EQUAL("Snare_rr1.wav", fileInSlot(snare, 0).c_str());
	STRCMP_EQUAL("Snare_rr2.wav", fileInSlot(snare, 1).c_str());
	STRCMP_EQUAL("Snare_rr3.wav", fileInSlot(snare, 2).c_str());

	// Different drums, a row each
	MultisampleRange& tom1 = zoneOf(*drumNamed(*world->kit, "Tom1"));
	CHECK_EQUAL(0, tom1.rrCount);
	STRCMP_EQUAL("Tom1.wav", fileInSlot(tom1, 0).c_str());
	MultisampleRange& tom2 = zoneOf(*drumNamed(*world->kit, "Tom2"));
	CHECK_EQUAL(0, tom2.rrCount);
	STRCMP_EQUAL("Tom2.wav", fileInSlot(tom2, 0).c_str());
}

TEST(KitFolderImport, VariationTagsMakeTakesToo) {
	writeFolder("VARS", {"Clap_var1.wav", "Clap_var2.wav", "Shaker Variation 1.wav", "Shaker Variation 2.wav"});
	loadAll("VARS");

	CHECK_EQUAL(2, numDrums(*world->kit));
	MultisampleRange& clap = zoneOf(*drumNamed(*world->kit, "Clap"));
	CHECK_EQUAL(1, clap.rrCount);
	STRCMP_EQUAL("Clap_var1.wav", fileInSlot(clap, 0).c_str());
	STRCMP_EQUAL("Clap_var2.wav", fileInSlot(clap, 1).c_str());
	MultisampleRange& shaker = zoneOf(*drumNamed(*world->kit, "Shaker"));
	CHECK_EQUAL(1, shaker.rrCount);
	STRCMP_EQUAL("Shaker Variation 1.wav", fileInSlot(shaker, 0).c_str());
	STRCMP_EQUAL("Shaker Variation 2.wav", fileInSlot(shaker, 1).c_str());
}

TEST(KitFolderImport, VelocityLayersOfAlternatingTakes) {
	writeFolder("LAYERS",
	            {"Snare_vel40_rr1.wav", "Snare_vel40_rr2.wav", "Snare_vel100_rr1.wav", "Snare_vel100_rr2.wav"});
	loadAll("LAYERS");

	CHECK_EQUAL(1, numDrums(*world->kit));
	MultisampleRange& snare = zoneOf(*drumNamed(*world->kit, "Snare"));
	CHECK_EQUAL(3, snare.rrCount);
	CHECK(snare.rrMode == MultisampleRange::RRMode::Velocity);
	for (uint8_t slot = 0; slot <= 3; slot++) {
		const bool soft = fileInSlot(snare, slot).starts_with("Snare_vel40_");
		CHECK_EQUAL(soft ? 1 : 71, snare.getVelocityRangeMin(slot));
		CHECK_EQUAL(soft ? 70 : 127, snare.getVelocityRangeMax(slot));
	}
}

TEST(KitFolderImport, AFifthTakeStartsAnotherRow) {
	writeFolder("FIVE", {"Hat_rr1.wav", "Hat_rr2.wav", "Hat_rr3.wav", "Hat_rr4.wav", "Hat_rr5.wav"});
	loadAll("FIVE");

	CHECK_EQUAL(2, numDrums(*world->kit));
	MultisampleRange& first = zoneOf(*drumNamed(*world->kit, "Hat"));
	CHECK_EQUAL(3, first.rrCount);
	STRCMP_EQUAL("Hat_rr4.wav", fileInSlot(first, 3).c_str());
	// The second row's name is made unique, as two rows' names are
	auto* second = static_cast<SoundDrum*>(world->kit->firstDrum->next);
	CHECK(second->drumName != "Hat");
	MultisampleRange& rest = zoneOf(*second);
	CHECK_EQUAL(0, rest.rrCount);
	STRCMP_EQUAL("Hat_rr5.wav", fileInSlot(rest, 0).c_str());
}

TEST(KitFolderImport, FilesWithoutTagsLoadARowEach) {
	// As before takes could share a row: numbers alone don't make files takes of one drum
	writeFolder("PLAIN", {"1-Snare.wav", "2-Snare.wav", "Kick.wav"});
	loadAll("PLAIN");

	CHECK_EQUAL(3, numDrums(*world->kit));
	for (char const* name : {"1-Snare", "2-Snare", "Kick"}) {
		MultisampleRange& zone = zoneOf(*drumNamed(*world->kit, name));
		CHECK_EQUAL(0, zone.rrCount);
		STRCMP_EQUAL((std::string(name) + ".wav").c_str(), fileInSlot(zone, 0).c_str());
	}
}

TEST(KitFolderImport, ARowWhoseOscillatorWasAWavetableLoadsItsSample) {
	// Switching the oscillator to a sample rebuilds its zones: the first take goes into the new one
	world->drum->sources[0].setOscType(OscType::WAVETABLE);
	writeFolder("WAVE", {"Kick_rr1.wav", "Kick_rr2.wav"});
	loadAll("WAVE");

	CHECK(world->drum->sources[0].oscType == OscType::SAMPLE);
	MultisampleRange& kick = zoneOf(*drumNamed(*world->kit, "Kick"));
	CHECK_EQUAL(1, kick.rrCount);
	STRCMP_EQUAL("Kick_rr1.wav", fileInSlot(kick, 0).c_str());
	STRCMP_EQUAL("Kick_rr2.wav", fileInSlot(kick, 1).c_str());
}

TEST(SynthFolderImport, ASoundsTakesShareAZoneWhateverNoteTheyreOn) {
	// Each take of a sound is pitched differently, as pitch detection often hears a drum's takes or a sound's
	// velocity layers: each would get its own zone if its note alone decided
	writeFolder("TAKES", {{"Kick_rr1.wav", 450},
	                      {"Kick_rr2.wav", 400},
	                      {"Snare_rr1.wav", 150},
	                      {"Snare_rr2.wav", 100},
	                      {"Tom_vel040.wav", 80},
	                      {"Tom_vel100.wav", 70}});
	loadMultisamples("TAKES");

	std::vector<MultisampleRange*> found = zones();
	CHECK_EQUAL(3, found.size());

	MultisampleRange& kick = *found[0];
	CHECK_EQUAL(1, kick.rrCount);
	CHECK(kick.rrMode == MultisampleRange::RRMode::Cycle);
	STRCMP_EQUAL("Kick_rr1.wav", fileInSlot(kick, 0).c_str());
	STRCMP_EQUAL("Kick_rr2.wav", fileInSlot(kick, 1).c_str());

	MultisampleRange& snare = *found[1];
	CHECK_EQUAL(1, snare.rrCount);
	STRCMP_EQUAL("Snare_rr1.wav", fileInSlot(snare, 0).c_str());
	STRCMP_EQUAL("Snare_rr2.wav", fileInSlot(snare, 1).c_str());

	// Two velocity layers, split halfway between their tags
	MultisampleRange& tom = *found[2];
	CHECK_EQUAL(1, tom.rrCount);
	CHECK(tom.rrMode == MultisampleRange::RRMode::Velocity);
	STRCMP_EQUAL("Tom_vel040.wav", fileInSlot(tom, 0).c_str());
	CHECK_EQUAL(1, tom.getVelocityRangeMin(0));
	CHECK_EQUAL(70, tom.getVelocityRangeMax(0));
	STRCMP_EQUAL("Tom_vel100.wav", fileInSlot(tom, 1).c_str());
	CHECK_EQUAL(71, tom.getVelocityRangeMin(1));
	CHECK_EQUAL(127, tom.getVelocityRangeMax(1));
}

TEST(SynthFolderImport, SamplesWithoutTagsGetAZoneForEachNote) {
	// A multisampled instrument, as before: a zone for each note, lowest first
	writeFolder("BASS", {{"Bass_A2.wav", 400}, {"Bass_A3.wav", 200}, {"Bass_A4.wav", 100}});
	loadMultisamples("BASS");

	std::vector<MultisampleRange*> found = zones();
	CHECK_EQUAL(3, found.size());
	const std::array<char const*, 3> files = {"Bass_A2.wav", "Bass_A3.wav", "Bass_A4.wav"};
	for (size_t z = 0; z < found.size(); z++) {
		CHECK_EQUAL(0, found[z]->rrCount);
		STRCMP_EQUAL(files[z], fileInSlot(*found[z], 0).c_str());
	}
}

TEST(SynthFolderImport, TakesKeepTheirOwnNotesAfterwards) {
	// The takes play from one zone, tuned alike, but each sample keeps its own note in memory, which a later load of
	// the file on its own starts from
	writeFolder("KICK", {{"Kick_rr1.wav", 450}, {"Kick_rr2.wav", 400}});
	loadMultisamples("KICK");

	std::vector<MultisampleRange*> found = zones();
	CHECK_EQUAL(1, found.size());
	MultisampleRange& kick = *found[0];
	CHECK_EQUAL(1, kick.rrCount);
	CHECK_EQUAL(kick.getVariantHolder(0)->transpose, kick.getVariantHolder(1)->transpose);
	DOUBLES_EQUAL(noteOfPeriod(450), static_cast<Sample*>(kick.getVariantHolder(0)->audioFile)->midiNote, 0.25);
	DOUBLES_EQUAL(noteOfPeriod(400), static_cast<Sample*>(kick.getVariantHolder(1)->audioFile)->midiNote, 0.25);
}

TEST(SynthFolderImport, AnotherSoundOnTheTakesNoteGetsAZoneOfItsOwn) {
	// Everything here is heard on one note once each sound's takes are put on their first one's. A sound's takes keep
	// their zone to themselves, and each zone keeps a key of its own; nothing is dropped
	writeFolder("ONENOTE", {{"Agogo.wav", 450},
	                        {"Clap_rr1.wav", 450},
	                        {"Clap_rr2.wav", 450},
	                        {"Kick_rr1.wav", 450},
	                        {"Kick_rr2.wav", 400},
	                        {"Kick_rr3.wav", 360},
	                        {"Kick_rr4.wav", 340}});
	loadMultisamples("ONENOTE");

	std::vector<MultisampleRange*> found = zones();
	CHECK_EQUAL(3, found.size());

	MultisampleRange& agogo = *found[0];
	CHECK_EQUAL(0, agogo.rrCount);
	STRCMP_EQUAL("Agogo.wav", fileInSlot(agogo, 0).c_str());

	MultisampleRange& clap = *found[1];
	CHECK_EQUAL(1, clap.rrCount);
	STRCMP_EQUAL("Clap_rr1.wav", fileInSlot(clap, 0).c_str());
	STRCMP_EQUAL("Clap_rr2.wav", fileInSlot(clap, 1).c_str());
	CHECK(clap.topNote > agogo.topNote);

	MultisampleRange& kick = *found[2];
	CHECK_EQUAL(3, kick.rrCount);
	const std::array<char const*, 4> kicks = {"Kick_rr1.wav", "Kick_rr2.wav", "Kick_rr3.wav", "Kick_rr4.wav"};
	for (uint8_t slot = 0; slot < kicks.size(); slot++) {
		STRCMP_EQUAL(kicks[slot], fileInSlot(kick, slot).c_str());
	}
	CHECK(kick.topNote > clap.topNote);
}

TEST(SynthFolderImport, AnInstrumentSampledSoftAndLoudGetsTwoLayersOnEachNote) {
	// No note stored in the files, and each loud take a few cents flat of its soft one, as real recordings often are.
	// Told only by their notes, the loud takes look out of order and get moved up a key, or dropped
	writeFolder("PIANO", {{"Piano_C3_vel40.wav", 337},
	                      {"Piano_C3_vel100.wav", 338},
	                      {"Piano_D3_vel40.wav", 300},
	                      {"Piano_D3_vel100.wav", 301},
	                      {"Piano_E3_vel40.wav", 268},
	                      {"Piano_E3_vel100.wav", 269}});
	loadMultisamples("PIANO");

	std::vector<MultisampleRange*> found = zones();
	CHECK_EQUAL(3, found.size());
	const std::array<char const*, 3> notes = {"Piano_C3_", "Piano_D3_", "Piano_E3_"};
	for (size_t z = 0; z < found.size(); z++) {
		MultisampleRange& zone = *found[z];
		CHECK_EQUAL(1, zone.rrCount);
		CHECK(zone.rrMode == MultisampleRange::RRMode::Velocity);
		for (uint8_t slot = 0; slot < 2; slot++) {
			std::string file = fileInSlot(zone, slot);
			CHECK_EQUAL(0, file.rfind(notes[z], 0));
			bool loud = file.find("vel100") != std::string::npos;
			CHECK_EQUAL(loud ? 71 : 1, zone.getVelocityRangeMin(slot));
			CHECK_EQUAL(loud ? 127 : 70, zone.getVelocityRangeMax(slot));
		}
	}
}
