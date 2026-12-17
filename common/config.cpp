#include "config.hpp"
#include "base/file_stream.hpp"
#include "base/log.hpp"
#include "base/memory_block.hpp"
#include "error_reporter.hpp"
#include "json_incl.hpp"
#include <cmath>
#include <limits>

std::unique_ptr<jkgm::config> jkgm::load_config_file()
{
    diagnostic_context dc("jkgm.json");
    auto rv = std::make_unique<config>();

    try {
        auto fs = jkgm::make_file_input_stream("jkgm.json");

        memory_block mb;
        memory_output_block mob(&mb);
        fs->copy_to(&mob);

        auto j = json::json::parse(mb.str());

        if(j.contains("jkgfxmod")) {
            j.at("jkgfxmod").get_to(rv->jkgfxmod);
        }

        if(j.contains("resolution")) {
            j.at("resolution").get_to(rv->resolution);
        }

        if(j.contains("windowed_resolution")) {
            auto const &wr = j.at("windowed_resolution");

            if(!wr.is_null()) {
                if(wr.is_array() &&
                   wr.size() == 2 &&
                   wr.at(0).is_number_integer() &&
                   wr.at(1).is_number_integer() &&
                   wr.at(0) > 0 &&
                   wr.at(1) > 0 &&
                   wr.at(0) <= 2147483647 &&
                   wr.at(1) <= 2147483647) {

                    rv->windowed_resolution = std::make_tuple(
                        wr.at(0).get<int>(),
                        wr.at(1).get<int>());
                }
                else {
                    LOG_WARNING(
                        "Invalid windowed_resolution; using resolution");
                }
            }
        }

        if(j.contains("correct_game_aspect_ratio")) {
            j.at("correct_game_aspect_ratio").get_to(rv->correct_game_aspect_ratio);
        }

        if(j.contains("correct_menu_aspect_ratio")) {
            j.at("correct_menu_aspect_ratio").get_to(rv->correct_menu_aspect_ratio);
        }

        if(j.contains("hud_scale")) {
            j.at("hud_scale").get_to(rv->hud_scale);
        }

        if(j.contains("windowed_hud_scale")) {
            auto const &whs = j.at("windowed_hud_scale");

            if(!whs.is_null()) {
                if(whs.is_number()) {
                    const double scale = whs.get<double>();

                    if(std::isfinite(scale) &&
                       scale >= std::numeric_limits<float>::min() &&
                       scale <= std::numeric_limits<float>::max()) {

                        rv->windowed_hud_scale =
                            static_cast<float>(scale);
                    }
                }

                if(!rv->windowed_hud_scale.has_value()) {
                    LOG_WARNING(
                        "Invalid windowed_hud_scale; using hud_scale");
                }
            }
        }

        // Optional MotS runtime field of view overrides.
        auto read_fov = [&](const char *name,
                            std::optional<int> &target) {
            if(!j.contains(name)) {
                return;
            }

            auto const &value = j.at(name);

            if(value.is_null()) {
                return;
            }

            if(value.is_number_integer() &&
               value >= 90 && value <= 127) {

                target = value.get<int>();
            }
            else {
                LOG_WARNING("Invalid FOV configuration: ", name);
            }
        };

        read_fov("fov", rv->fov);
        read_fov("windowed_fov", rv->windowed_fov);

        if(j.contains("max_anisotropy")) {
            j.at("max_anisotropy").get_to(rv->max_anisotropy);
        }

        if(j.contains("antialiasing")) {
            auto const &em = j["antialiasing"];
            if(!em.is_null()) {
                antialiasing_config aa;
                aa.type = em.at("type").get_to(aa.type);

                if(em.contains("samples")) {
                    em.at("samples").get_to(aa.samples);
                }

                if(em.contains("min_sample_factor")) {
                    em.at("min_sample_factor").get_to(aa.min_sample_factor);
                }

                rv->antialiasing = aa;
            }
        }

        if(j.contains("enable_bloom")) {
            j.at("enable_bloom").get_to(rv->enable_bloom);
        }

        if(j.contains("enable_ssao")) {
            j.at("enable_ssao").get_to(rv->enable_ssao);
        }

        if(j.contains("enable_parallax")) {
            j.at("enable_parallax").get_to(rv->enable_parallax);
        }

        if(j.contains("enable_texture_replacements")) {
            j.at("enable_texture_replacements").get_to(rv->enable_texture_replacements);
        }

        if(j.contains("enable_texture_filtering")) {
            j.at("enable_texture_filtering").get_to(rv->enable_texture_filtering);
        }

        if(j.contains("enable_posterized_lighting")) {
            j.at("enable_posterized_lighting").get_to(rv->enable_posterized_lighting);
        }

        if(j.contains("enable_vsync")) {
            j.at("enable_vsync").get_to(rv->enable_vsync);
        }

        if(j.contains("command")) {
            j.at("command").get_to(rv->command);
        }

        if(j.contains("data_path")) {
            j.at("data_path").get_to(rv->data_path);
        }

        if(j.contains("log_path")) {
            auto const &em = j["log_path"];
            if(!em.is_null()) {
                rv->log_path = em;
            }
        }

        if(j.contains("vram_texture_preload_size")) {
            j.at("vram_texture_preload_size").get_to(rv->vram_texture_preload_size);
        }
    }
    catch(std::exception const &e) {
        LOG_WARNING("Failed to load configuration file: ", e.what());
        report_warning_message(
            str(format("JkGfxMod could not load the jkgm.json configuration file. This session "
                       "will use the default options.\n\nDetails: ",
                       e.what())));
    }

    return rv;
}