/*
 * micd echo-path pieces from #551, through micd's own code (micd.c is
 * compiled in with its main renamed):
 *  - the per-microphone FIR removes a reference heard through the loaded IR,
 *    for IR files of any length up to 512 taps (fixed row stride);
 *  - IR files that are not whole seven-channel tap sets, or longer than 512
 *    taps, are rejected rather than truncated;
 *  - the model profile parses (ref lane, IR file, positions, beam mics) and
 *    bad or missing fields keep the defaults;
 *  - the owner switches default off / to 80 Hz and only exact values turn
 *    them on; the beam set widens to all seven microphones only while the
 *    measured path is in use.
 */
#define main micd_main
#include "../src/adapter/micd.c"
#undef main

#include <sys/stat.h>

static int failures;

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
        ++failures; \
    } \
} while (0)

static char directory[128];

static void put(const char *name, const void *data, size_t size)
{
    char path[256];
    FILE *file;

    snprintf(path, sizeof(path), "%s/%s", directory, name);
    if (!data) {
        (void)unlink(path);
        return;
    }
    file = fopen(path, "wb");
    if (!file || fwrite(data, 1, size, file) != size) {
        fprintf(stderr, "cannot write %s\n", path);
        exit(1);
    }
    fclose(file);
}

static void put_text(const char *name, const char *text)
{
    put(name, text, text ? strlen(text) : 0);
}

/* Writes a 7 x ntaps IR: channel c hears the reference at delay 1 + c with
 * gain 0.5 and a smaller echo at delay ntaps - 1. */
static void write_ir(const char *name, int ntaps)
{
    static int16_t taps[LE_VOICE_LOGICAL_CHANNELS * MIC_IR_MAX_TAPS];
    int c;

    memset(taps, 0, sizeof(taps));
    for (c = 0; c < LE_VOICE_LOGICAL_CHANNELS; ++c) {
        taps[c * ntaps + 1 + c] = 16384;
        taps[c * ntaps + ntaps - 1] = (int16_t)(-3000 - 500 * c);
    }
    put(name, taps, (size_t)LE_VOICE_LOGICAL_CHANNELS * (size_t)ntaps *
                        sizeof(int16_t));
}

static void test_fir_subtraction(int ntaps)
{
    char path[256];
    unsigned int seed = 7;
    int16_t reference[4000];
    double residual = 0.0, echo = 0.0;
    int i, c, t;

    snprintf(path, sizeof(path), "%s/ir-%d.bin", directory, ntaps);
    write_ir(strrchr(path, '/') + 1, ntaps);
    CHECK(mic_ir_load(path) == 0);
    CHECK(mic_ir_ntaps == ntaps);
    for (i = 0; i < 4000; ++i) {
        seed = seed * 1103515245U + 12345U;
        reference[i] = (int16_t)((int)((seed >> 16) % 16001) - 8000);
    }
    for (i = 0; i < 4000; ++i) {
        mic_ir_hist[mic_ir_pos] = reference[i];
        mic_ir_hist[mic_ir_pos + (unsigned int)mic_ir_ntaps] = reference[i];
        for (c = 0; c < LE_VOICE_LOGICAL_CHANNELS; ++c) {
            /* What this microphone hears: the reference through its IR. */
            double heard = 0.0;
            int16_t out;

            for (t = 0; t < ntaps && t <= i; ++t) {
                int tap = (t == 1 + c) ? 16384
                          : (t == ntaps - 1) ? -3000 - 500 * c : 0;
                heard += (double)reference[i - t] * tap / 32768.0;
            }
            out = mic_ir_subtract((unsigned int)c,
                                  (int16_t)lrint(heard));
            if (i >= ntaps) {
                residual += (double)out * out;
                echo += heard * heard;
            }
        }
        if (++mic_ir_pos == (unsigned int)mic_ir_ntaps)
            mic_ir_pos = 0;
    }
    printf("micd fir: %d taps, echo %.1f dB below input\n", ntaps,
           10.0 * log10(echo / (residual + 1e-9)));
    CHECK(residual < echo * 1e-4);   /* > 40 dB of the modelled echo gone */
}

static void test_ir_rejects(void)
{
    char path[256];
    static int16_t big[LE_VOICE_LOGICAL_CHANNELS * (MIC_IR_MAX_TAPS + 1)];

    snprintf(path, sizeof(path), "%s/odd.bin", directory);
    put("odd.bin", big, LE_VOICE_LOGICAL_CHANNELS * 2 * 10 + 2);
    CHECK(mic_ir_load(path) < 0);
    CHECK(mic_ir_ntaps == 0);
    put("odd.bin", big, 3);
    CHECK(mic_ir_load(path) < 0);
    snprintf(path, sizeof(path), "%s/long.bin", directory);
    put("long.bin", big, sizeof(big));
    CHECK(mic_ir_load(path) < 0);
    CHECK(mic_ir_ntaps == 0);
    snprintf(path, sizeof(path), "%s/empty.bin", directory);
    put("empty.bin", big, 0);
    CHECK(mic_ir_load(path) < 0);
    snprintf(path, sizeof(path), "%s/full.bin", directory);
    write_ir("full.bin", MIC_IR_MAX_TAPS);
    CHECK(mic_ir_load(path) == 0 && mic_ir_ntaps == MIC_IR_MAX_TAPS);
    snprintf(path, sizeof(path), "%s/missing.bin", directory);
    CHECK(mic_ir_load(path) < 0);
}

static void test_model_profile(void)
{
    char dt[192], models[192], path[256];
    struct mic_model model;
    FILE *file;

    snprintf(dt, sizeof(dt), "%s/dt", directory);
    snprintf(models, sizeof(models), "%s/models", directory);
    CHECK(mkdir(dt, 0700) == 0);
    snprintf(path, sizeof(path), "%s/device_type_id", dt);
    CHECK(mkdir(path, 0700) == 0);
    CHECK(mkdir(models, 0700) == 0);
    setenv("LE_MIC_MODEL_DIR", models, 1);

    /* No device type: defaults. */
    mic_model_load(dt, &model);
    CHECK(model.ref_lane == 7 && !model.ir_file[0] && !model.mic_pos_count &&
          !model.beam_mic_mask);

    snprintf(path, sizeof(path), "%s/device_type_id/value", dt);
    file = fopen(path, "w");
    fputs("TESTMODEL\n", file);
    fclose(file);
    /* Device type but no profile: defaults. */
    mic_model_load(dt, &model);
    CHECK(model.ref_lane == 7 && !model.ir_file[0]);

    snprintf(path, sizeof(path), "%s/TESTMODEL.json", models);
    file = fopen(path, "w");
    fputs("{\"name\":\"t\",\"ir_file\":\"t.bin\","
          "\"mic_x_um\":[1,2,3,4,5,6,7],\"mic_y_um\":[7,6,5,4,3,2,1],"
          "\"beam_mics_default\":[0,2,6],"
          "\"capture\":{\"channels\":9,\"ref_lane\":8}}", file);
    fclose(file);
    mic_model_load(dt, &model);
    CHECK(model.ref_lane == 8);
    CHECK(!strcmp(model.ir_file, "t.bin"));
    CHECK(model.mic_pos_count == 7 && model.mic_x_um[6] == 7.0 &&
          model.mic_y_um[0] == 7.0);
    CHECK(model.beam_mic_mask == 0x45U);
    CHECK(beam_mic_mask(&model, 0) == 0x45U);

    file = fopen(path, "w");
    fputs("{\"mic_x_um\":[1,2,3],\"mic_y_um\":[1,2],"
          "\"capture\":{\"ref_lane\":12}}", file);
    fclose(file);
    mic_model_load(dt, &model);
    CHECK(model.ref_lane == 7);          /* out of range keeps the default */
    CHECK(model.mic_pos_count == 0);     /* x/y counts disagree */
    CHECK(beam_mic_mask(&model, 0) == LE_BEAM_DEFAULT_MIC_MASK);
    CHECK(beam_mic_mask(&model, 1) == LE_BEAM_ALL_MIC_MASK);
    unsetenv("LE_MIC_MODEL_DIR");
}

static void test_tuning_switches(void)
{
    setenv("LE_MIC_TUNING_DIR", directory, 1);
    CHECK(!mic_echo_fir_enabled());
    CHECK(!mic_post_aec_enabled());
    CHECK(mic_highpass_hz() == 80);
    mic_ir_ntaps = 24;
    CHECK(!measured_path_in_use());       /* IR alone changes nothing */
    put_text("mic-echo-fir", "1\n");
    put_text("mic-highpass-hz", "120\n");
    CHECK(mic_echo_fir_enabled());
    CHECK(mic_highpass_hz() == 120);
    CHECK(measured_path_in_use());
    mic_ir_ntaps = 0;
    CHECK(!measured_path_in_use());       /* no IR, no measured path */
    put_text("mic-echo-fir", "yes\n");
    put_text("mic-highpass-hz", "5000\n");
    CHECK(!mic_echo_fir_enabled());
    CHECK(mic_highpass_hz() == 80);
    put_text("mic-echo-fir", "2");
    put_text("mic-highpass-hz", "19");
    CHECK(!mic_echo_fir_enabled());
    CHECK(mic_highpass_hz() == 80);
    /* Without SpeexDSP in this build the post stage cannot turn on. */
    put_text("mic-post-aec", "1\n");
    CHECK(mic_post_aec_enabled() == MIC_POST_AEC_BUILT);
    put_text("mic-echo-fir", NULL);
    put_text("mic-post-aec", NULL);
    put_text("mic-highpass-hz", NULL);
    unsetenv("LE_MIC_TUNING_DIR");
}

int main(void)
{
    char command[256];

    snprintf(directory, sizeof(directory), "/tmp/libreecho-micd-dsp-%ld",
             (long)getpid());
    if (mkdir(directory, 0700) != 0) {
        perror(directory);
        return 1;
    }
    test_fir_subtraction(48);
    test_fir_subtraction(MIC_IR_MAX_TAPS);
    test_fir_subtraction(3 + LE_VOICE_LOGICAL_CHANNELS);
    test_ir_rejects();
    test_model_profile();
    test_tuning_switches();
    snprintf(command, sizeof(command), "rm -rf '%s'", directory);
    if (system(command) != 0)
        ++failures;
    if (failures)
        return 1;
    puts("micd dsp: FIR subtraction, IR validation, model profile, owner "
         "switches: ok");
    return 0;
}
