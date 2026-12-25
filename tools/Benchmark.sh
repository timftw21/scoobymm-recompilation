#!/usr/bin/env bash
# Linux counterpart of Benchmark.ps1: a hidden, muted, repeatable scene with
# the same scripted input, measured over FRAMES presented scanouts.
#   bash tools/Benchmark.sh [--scene Menu|Library|Walk|Ghost|Movie] [--refresh-rate HZ] [--frames N]
#        [--game PATH] [--xbe DEFAULT.xbe --disc DISC.xiso] [--output DIR] [--render-scale 1..6]
#        [--msaa 1|2|4|8] [--fxaa] [--anisotropy 1|2|4|8|16] [--upscaled-hud] [--aspect 4:3|16:9|16:10|21:9]
# Without --xbe and --disc the game uses its default paths (data/local beside the repository).
set -euo pipefail
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd -P)
scene=Library refresh=360 frames=240 game= output= xbe= disc= scale=1 msaa=1 fxaa=0 anisotropy=1 hud=0 aspect=16:9
while (( $# )); do
    case $1 in
        --scene) scene=$2; shift 2 ;;
        --refresh-rate) refresh=$2; shift 2 ;;
        --frames) frames=$2; shift 2 ;;
        --game) game=$2; shift 2 ;;
        --output) output=$2; shift 2 ;;
        --xbe) xbe=$2; shift 2 ;;
        --disc) disc=$2; shift 2 ;;
        --render-scale) scale=$2; shift 2 ;;
        --msaa) msaa=$2; shift 2 ;;
        --fxaa) fxaa=1; shift ;;
        --anisotropy) anisotropy=$2; shift 2 ;;
        --upscaled-hud) hud=1; shift ;;
        --aspect) aspect=$2; shift 2 ;;
        *) echo "Unknown option $1. See the header of tools/Benchmark.sh." >&2; exit 2 ;;
    esac
done
[[ $scene =~ ^(Menu|Library|Walk|Ghost|Movie)$ ]] || { echo 'Scene must be Menu, Library, Walk, Ghost or Movie.' >&2; exit 2; }
[[ $refresh =~ ^[0-9]+$ ]] && (( refresh <= 1000 )) || { echo 'Refresh rate must be 0..1000.' >&2; exit 2; }
[[ $frames =~ ^[0-9]+$ ]] && (( frames >= 30 && frames <= 3000 )) || { echo 'Frames must be 30..3000.' >&2; exit 2; }
[[ $scale =~ ^[1-6]$ && $msaa =~ ^(1|2|4|8)$ && $anisotropy =~ ^(1|2|4|8|16)$ && $aspect =~ ^(4:3|16:9|16:10|21:9)$ ]] ||
    { echo 'Invalid render option.' >&2; exit 2; }
[[ -n $game ]] || game="${SCOOBYMM_BUILD_DIRECTORY:-$root/build/linux}/scoobymm"
[[ -x $game ]] || { echo "Build the game first (bash Build.sh): $game is missing." >&2; exit 1; }
[[ -n $output ]] || output="$root/build/benchmarks/$(date +%F)/bench-$scene-$(date +%Y%m%d-%H%M%S-%N | cut -c1-21)"
mkdir -p -- "$output/profile"
printf 'render_scale=%s\nmsaa=%s\nfxaa=%s\nanisotropy=%s\nupscaled_hud=%s\n' "$scale" "$msaa" "$fxaa" "$anisotropy" "$hud" \
    > "$output/profile/settings.cfg"
# Navigate at the original cadence so the same input reaches the same scene at every cap.
options=(--hidden --mute --no-vsync --aspect "$aspect" --refresh-rate 30 --storage "$output/profile" --report "$output/session.json")
if [[ $scene != Movie ]]; then
    last=22; [[ $scene == Menu ]] && last=12
    for n in $(seq 1 $last); do options+=(--start-at-scanout $((n*10))); done
fi
case $scene in
    # A 100-frame sample starting at scanout 100 stays inside WBPH.XMV,
    # where consecutive pictures are 33 or 34 milliseconds apart.
    Movie) start=70 ;;
    Menu) options+=(--start-at-scanout 720); start=800 ;;
    *)
        for n in $(seq 1 20); do options+=(--confirm-at-scanout $((250+n*34))); done
        start=1100
        if [[ $scene == Ghost ]]; then
            # Walk through the double doors, dismiss the save tutorial and approach the blue ghost.
            options+=(--stick-at-scanout 1130 55 0 32767 --stick-at-scanout 1185 13 28000 13000
                      --stick-at-scanout 1198 58 0 32767 --confirm-at-scanout 1256 --confirm-at-scanout 1456
                      --stick-at-scanout 1511 65 0 -32767 --confirm-at-scanout 1576
                      --stick-at-scanout 1650 23 32767 0 --stick-at-scanout 1673 45 -3600 32500
                      --confirm-at-scanout 1868 --stick-at-scanout 1943 35 2500 32600)
            start=1978
        fi ;;
esac
measure=$((start+30))
[[ $scene != Walk ]] || options+=(--stick-at-scanout "$measure" "$frames" 32767 0)
options+=(--refresh-at-scanout "$start" "$refresh" --performance "$output/performance" --performance-at "$measure"
          --performance-frames "$frames" --frame "$output/scene.png" --frame-index $((measure+frames+1))
          --frames $((measure+frames+2)))
[[ -z $xbe && -z $disc ]] || { [[ -n $xbe && -n $disc ]] || { echo 'Pass both --xbe and --disc, or neither.' >&2; exit 2; }; options=("$xbe" "$disc" "${options[@]}"); }
# DXVK Native needs an SDL video driver with Vulkan; a hidden window works on both X11 and Wayland.
code=0
"$game" "${options[@]}" || code=$?
(( code == 0 )) || { echo "Game stopped with exit code $code. See $output/session.json" >&2; exit "$code"; }
stats="$output/performance/performance.json"
field() { grep -o "\"$1\":\(\"[^\"]*\"\|\[[^]]*\]\|[^,}]*\)" "$stats" | head -1 | cut -d: -f2- | tr -d '"'; }
object() { grep -o "\"$1\":{[^}]*}" "$stats" | head -1 | cut -d: -f2-; }
[[ $(field scanouts) == "$frames" ]] || { echo "Measurement ended early. See $output/performance" >&2; exit 1; }
if [[ $scene != Movie ]]; then
    [[ $(field overlay_scanouts) == 0 && $(field guest_flips) == "$frames" && $(field engine_updates) != 0 ]] ||
        { echo "The sample left the rendered game scene. Check $output/scene.png and performance.csv." >&2; exit 1; }
    expected=coll_level1; [[ $scene == Menu ]] && expected=title_camera; [[ $scene == Ghost ]] && expected=medghostlevelone
    grep -q "\"name\":\"$expected\"" "$output/session.json" ||
        { echo "Expected $expected in the captured scene. Check $output/scene.png." >&2; exit 1; }
else
    overlays=$(field overlay_scanouts)
    (( overlays >= (frames < 100 ? frames : 100) && $(field presentations) >= overlays )) ||
        { echo "The movie sample missed overlays or dropped presentations. Check $output/performance." >&2; exit 1; }
fi
for key in processor graphics_adapter render_size window_size refresh_rate measured_scanouts_per_second presentations_per_second \
           guest_flips presentations engine_updates simulation_ms measured_ms process_lifetime_peak_working_set_bytes; do
    printf '%-40s: %s\n' "$key" "$(field $key)"
done
for key in frame game_thread_cpu submission gpu_wait gpu_command_span; do printf '%-40s: %s\n' "$key" "$(object $key)"; done
echo "Results in $output"
