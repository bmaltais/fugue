# shellcheck shell=bash disable=SC2034
# Running a template: File > Templates…, open a template, show its graph and press Run. With no GPU and no models (the default, tour_stand_in in
# lib.sh) a stand-in helper answers at once and draws the template's preview; TOUR_REAL=1 runs it for real with the models of this machine. Targets are found by
# objectName (tours/lib.sh), never by pixel. The template is the first of TOUR_TEMPLATE_CHOICES that is ready, or the one
# in TOUR_TEMPLATE; none ready fails before anything is recorded, naming the missing models.
TOUR_OUT=docs/images/tour-run-template.avif
TOUR_SIZE=1280x800
TOUR_MAX_SECONDS=420
TOUR_TEMPLATE_CHOICES=(flux2-klein-4b flux2-klein-9b z-image-turbo image-upscale)

# shellcheck source=lib.sh
source "$TOUR_DIR/lib.sh"
tour_requires() { tour_find_helper; tour_pick_template; }
tour_prepare() { probe_prepare; tour_stand_in; }

# The first frames of a software-GL window are slow: let it settle before filming starts.
tour_setup() { sleep 10; }

tour_play() {
  wait_until "app_window_up" 60
  sleep 1
  template_open "$TOUR_TEMPLATE"
  # An app opens as its simple screen; the graph is what the clip shows.
  show_graph
  menu_command view.fit 1.5 '*MenuTitle-View'
  local before after last settled end
  before=$(probe_count "thumbnail/*") || tour_fail "the app does not answer"
  menu_command run.start 1 menuTitle-2
  # Finished means a new picture is on a node (a node with a picture has more items below its "thumbnail" than one without) and
  # no more come for a while. (The run pill is no sign: it stays, as "Done in
  # 0:12", until the next run; a failed run shows no picture, so it fails here.)
  last=$before settled=$SECONDS end=$((SECONDS + 400))
  while ((SECONDS < end)); do
    after=$(probe_count "thumbnail/*") || tour_fail "the app stopped answering"
    if ((after != last)); then last=$after; settled=$SECONDS; fi
    ((last > before && SECONDS - settled >= 4)) && break
    sleep 0.5
  done
  ((last > before && SECONDS - settled >= 4)) || tour_fail "the run showed no picture in time"
  sleep 3                      # the finished graph, with the picture on the nodes
}
