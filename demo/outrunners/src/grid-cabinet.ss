(include "assignments.ss")
(include "traffic.ss")
(include "audio.ss")
(include "grid-samples.ss")
(include "grid-exchange.ss")
(include "grid-scenery.ss")
(include "grid-hud.ss")
(include "grid-panel.ss")
(include "attract.ss")

(define CrashState
  (struct 'CrashState
    '(restitution speed-decay lateral-decay gravity table
      active? cooldown pending-hit speed-offset lateral-offset vertical-vel vertical-pos
      follow-up delay)))

(define (make-crash-state program car)
  (let ((addr (rom-u32 program (+ 33462 (* 4 car)))))
    (CrashState (rom-u16 program addr) (rom-u16 program (+ addr 2))
                (rom-u16 program (+ addr 4)) (rom-u16 program (+ addr 6))
                (+ addr 8) #f 0 #f 0 0 0 0 0 0)))

;; 0x746c..0x7639: Stage 5 GOAL celebration sequence (0x97cc target, 0x978c victory body).
(define GoalState (struct 'GoalState '(phase target-dist target-lat target-speed hold done? centiseconds age)))
(define (make-goal-state) (GoalState 'none 0 0 0 0 #f #f 0))

(define GridCabinet
  (struct 'GridCabinet
    '(roms renderer window position number transmission vehicle samples timer driving-walks
      road limit pending saved mixer group companion scenery panel radio hud wheels
      outgoing received lists phase half seconds adjustment race received-race copied?
      stage next-section fork-choice pending-fork? choices route
      outgoing-fork received-fork seen-fork
      outgoing-event received-event seen-event event-choice received-choice
      traffic-tables traffic-schedule traffic-callbacks traffic-section crash goal timeout sound
      mid-projection prev-shot prev-car prev-root)))

;; Rows are borrowed until the next write to that phase. #f means no
;; profile has been scanned into it. Root is not a visible sprite buffer.
(define GridPublication (struct 'GridPublication '(kind root phase rows scroll video panel sound-command)))

(define (draw-grid-publication! renderer publication)
  (draw-grid-layers! renderer (ref publication 'rows) (ref publication 'video)
                     (ref publication 'scroll) (ref publication 'root)))

(define (make-grid-cabinet roms renderer window number transmission cursor limit pending saved lists phase adjustment)
  (build-grid-cabinet roms renderer window number transmission (make-grid-samples cursor #f)
                      limit pending saved lists phase adjustment))

(define (build-grid-cabinet roms renderer window number transmission samples limit pending saved lists phase adjustment)
  (unless (and (integer? adjustment) (<= -5 adjustment 5))
    (error "Invalid OutRunners solo grid adjustment"))
  (let* ((program (ref roms 'program))
         (tuning (car-tuning program number (positive? transmission)))
         (position (starting-position program window))
         (empty (GridRecord 0 0 #f #f #f))
         (section (ref (ref window 'section) 'number)) (tables (traffic-tables program)))
    (GridCabinet roms renderer window position number transmission (make-vehicle tuning)
                 samples #f 0 (make-grid-road) limit pending saved
                 (read-mixer-fade program 72106) #f #f #f (make-grid-panel) #f (make-grid-hud) (idle-grid-wheels)
                 empty empty lists phase 'walk (+ 40 adjustment) adjustment #f #f #f
                 0 section 0 #f (make-vector 5 0) (make-vector 6 section) 0 0 0 0 0 0 0 0
                 tables (make-traffic-schedule tables section (GameAssignments 1 (make-vector 6 0) #f #f) 12288)
                 '() section (make-crash-state program number) (make-goal-state) #f (make-sound-queue)
                 (make-road-projection) #f #f #f)))

;; 0x3f595 publishes before 0x3f608 exchanges stacks. With the other
;; seat idle, every 30 Hz walk is followed by two 60 Hz VBLANKs:
;; - 'vblank-a (closing the player's walk): publishes companion sprites,
;;   saved scroll, road table at phase, and flips sprite flag.
;; - 'vblank-b (alternating VBLANK): publishes primary sprites, midpoint
;;   scroll (updating saved := pending), and road table at phase.
(define (grid-interrupt! cabinet)
  (let ((half (ref cabinet 'half)) (phase (ref cabinet 'phase))
        (tables (ref (ref cabinet 'road) 'tables)) (lists (ref cabinet 'lists))
        (view (ref (ref cabinet 'renderer) 'view))
        (panel (ref (ref cabinet 'panel) 'row)))
    (cond ((eq? half 'vblank-a)
           (let ((root (publish-walk-lists! lists (ref cabinet 'group) (ref cabinet 'companion)))
                 (rows (ref tables phase)) (scroll (ref cabinet 'saved)))
             (setf! cabinet 'group #f)
             (setf! cabinet 'companion #f)
             (setf! cabinet 'phase (modulo (+ phase 1) 4))
             (setf! cabinet 'half 'vblank-b)
             (GridPublication 'walk root phase rows scroll (ref view 'published) panel
                              (dequeue-sound-command! (ref cabinet 'sound)))))
          ((eq? half 'vblank-b)
           ;; 0x3f521 skips straight to sprite publication on A. Only B
           ;; drains the palettes (0x3f693), copies pages and sets banks.
           ;; 0x33a1 installs the grid at elapsed 0. States 0x18 and
           ;; 0x19 advance, 0x1a enables display, then 0x33f9 starts fade 1.
           (let ((elapsed (ref (ref cabinet 'samples) 'elapsed)) (mixer (ref cabinet 'mixer)))
             (when (and elapsed (>= elapsed 4)) (advance-mixer-fade! mixer))
             (setf! view 'published
                    (race-video view (ref (ref view 'road) 'pages)
                                (- (modulo (+ (ref mixer 'value) 32) 64) 32))))
           (let* ((root (publish-idle-lists! lists))
                  (rows (ref tables phase))
                  (scroll (grid-mid-scroll (ref cabinet 'saved) (ref cabinet 'pending))))
             (setf! cabinet 'saved (ref cabinet 'pending))
             (setf! cabinet 'phase (modulo (+ phase 1) 4))
             (setf! cabinet 'half 'walk)
             (GridPublication 'idle root phase rows scroll (ref view 'published) panel #f)))
          (else (error "OutRunners grid still waiting for walk")))))

;; 0xee87 (mode 5), 0xefee (mode 11), 0xf0a3 (mode 4) -> 0xf15c..0xf19c.
;; `half-back?` projects the vehicle at t=0.5 between the previous and current walk.
(define (grid-traffic-batch roms window projection object half-back?)
  (let* ((spec (ref object 'spec)) (mode (ref spec 'mode))
         (raw-pos (ref object 'position))
         (raw-frac (if half-back? (- (ref object 'fraction) (* 0.5 (ref object 'speed))) (ref object 'fraction)))
         (pos (cond ((< raw-frac 0.0) (- raw-pos 1))
                    ((>= raw-frac 128.0) (+ raw-pos 1))
                    (else raw-pos)))
         (frac (cond ((< raw-frac 0.0) (+ raw-frac 128.0))
                     ((>= raw-frac 128.0) (- raw-frac 128.0))
                     (else raw-frac)))
         (travel (ref projection 'first))
         (count (ref projection 'count)) (offset (- pos travel)))
    (cond
      ((= mode 4)
       (and (>= offset 0) (< offset count)
            (let* ((p0 (ref (ref projection 'points) offset))
                   (scale0 (ref p0 'scale)))
              (and (positive? scale0)
                   (let* ((x (+ (ref p0 'x) (/ (* (ref spec 'lateral) scale0) 4096.0)))
                          (y (+ (ref p0 'y) (/ (* (ref spec 'y) scale0) 4096.0)))
                          (scale (* scale0 (expt 2.0 (- (ref spec 'field44) 4)))))
                     (and (<= -416.0 x 416.0) (<= -352.0 y 128.0) (>= scale 1.0)
                          (grid-frame-batch roms (ref p0 'priority) (ref spec 'model) (ref object 'frame)
                                            (ref spec 'palette) x y scale #f)))))))
      (else
       (and (>= offset 0) (< (+ offset 1) count)
            (let ((point (grid-fractional-point window projection pos (ref spec 'lateral)
                                                (ref spec 'side) frac)))
              (and point
                   (let* ((x (ref point 'x)) (y (ref point 'y))
                          (shift (if (= mode 11) -3 (- (ref spec 'field44) 4)))
                          (scale (* (ref point 'scale) (expt 2.0 shift))))
                     ;; 0xf16b records even a horizontally clipped projection.
                     (unless half-back? (setf! object 'screen-x (floor (+ 0.5 x))))
                     (and (<= -416.0 x 416.0) (<= -352.0 y 128.0) (>= scale 1.0)
                          (grid-frame-batch roms (ref point 'priority) (ref spec 'model) (ref object 'frame)
                                            (ref spec 'palette) x y scale #f))))))))))

;; 0x12896..0x12909: exact 16-bit halfword overlap test between
;; received player box (0x12928) and traffic box (model + 8).
(define (traffic-contact? program window received object)
  (let* ((spec (ref object 'spec)) (box (ref spec 'box)))
    (and box (ref received 'car)
         (let* ((car (ref received 'car)) (motion (ref received 'launch))
                (base (+ 76072 (* 8 (ref car 'number))))
                (progress (if motion (ref motion 'progress) 0))
                (p-front (signed-half (+ progress (rom-u16 program base))))
                (p-rear (signed-half (+ progress (rom-u16 program (+ base 2)))))
                (p-left (signed-half (+ (ref car 'lateral) (rom-u16 program (+ base 4)))))
                (p-right (signed-half (+ (ref car 'lateral) (rom-u16 program (+ base 6)))))
                (r6 (signed-half (+ (* 128 (- (ref object 'position) (ref car 'distance)))
                                    (ref object 'fraction))))
                (hw (road-half-width (road-point window (ref object 'position))))
                (r8 (signed-half (+ (* (ref spec 'side) hw) (ref spec 'lateral))))
                (t-front (signed-half (+ r6 (ref box 0))))
                (t-rear (signed-half (+ r6 (ref box 1))))
                (t-left (signed-half (+ r8 (ref box 2))))
                (t-right (signed-half (+ r8 (ref box 3)))))
           (define (opposite? a b)
             (not (eq? (negative? (signed-half a)) (negative? (signed-half b)))))
           (and (opposite? (- t-rear p-front) (- t-front p-rear))
                (opposite? (- t-right p-left) (- t-left p-right)))))))
;; 0x13f53 -> 0xf579 for traffic animations.
(define (advance-traffic-animation! roms object)
  (let ((delay (ref object 'delay)))
    (when (positive? delay)
      (let ((rem (- (ref object 'anim-remaining) 1)))
        (if (positive? rem)
            (setf! object 'anim-remaining rem)
            (let* ((program (ref roms 'program))
                   (next (+ (ref object 'frame) 1))
                   (base (rom-u32 program (+ 213304 (* 4 (ref (ref object 'spec) 'model)))))
                   (ptr (if (< base 1048576)
                            (rom-u32 program (+ base 4 (* next 4)))
                            (rom-u32 (ref roms 'data) (+ (- base 1048576) 4 (* next 4))))))
              (setf! object 'anim-remaining delay)
              (cond ((zero? ptr) #f)
                    ((= ptr 4294967295) (setf! object 'frame 0))
                    (else (setf! object 'frame next)))))))))

;; 0x13a38..0x13f61: switch traffic section when driver crosses into
;; new section, dispatch due events, move, retire, and push visible traffic into `out`.
(define (update-grid-traffic-into! cabinet roms window projection driver pitch out)
  (let* ((schedule (ref cabinet 'traffic-schedule))
         (travel (ref driver 'travel))
         (distance (ref driver 'distance))
         (goal? (not (eq? (ref (ref cabinet 'goal) 'phase) 'none)))
         (viewer (road-point window distance))
         (program (ref roms 'program))
         (sec-num (ref (ref window 'section) 'number)))
    (when (and (not (= sec-num (ref cabinet 'traffic-section)))
               (>= travel (ref window 'section-start)))
      (setf! cabinet 'traffic-section sec-num)
      (change-traffic-section! schedule (ref cabinet 'traffic-tables) sec-num travel))
    ;; 0x11f2c visits appended callbacks this walk. The dispatcher appends all
    ;; leaders before existing vehicles can append timers or leaders add followers.
    (let ((callbacks (ref cabinet 'traffic-callbacks)) (crash (ref cabinet 'crash))
          (live '()) (leaders '()) (timers '()) (followers '()))
      (define (command! command) (enqueue-sound-command! (ref cabinet 'sound) command))
      (define (spawn! event at)
        (let* ((group (traffic-group event at)) (leader (ref group 0)) (spec (ref leader 'spec)))
          (when (eq? (ref spec 'behavior) 'timed)
            (let ((delay (sprite-frame-delay roms (ref spec 'model))))
              (setf! leader 'delay delay)
              (setf! leader 'anim-remaining delay)))
          (set! leaders (cons leader leaders))
          (let loop ((index 1))
            (when (< index (vector-length group))
              (set! followers (cons (ref group index) followers))
              (loop (+ index 1))))))
      (define (visible! obj)
        (let* ((spec (ref obj 'spec)) (timed? (eq? (ref spec 'behavior) 'timed)))
          (unless timed?
            (orient-traffic! program obj viewer (road-point window (ref obj 'position))
                             (floor (+ 0.5 pitch))))
          (when (and (not (ref crash 'active?)) (zero? (ref crash 'cooldown))
                     (not (ref crash 'pending-hit))
                     (traffic-contact? program window (ref cabinet 'received) obj))
            (unless timed? (setf! obj 'hit-step 1))
            (setf! crash 'pending-hit obj)
            ;; 0x13f62..0x13f94: (walks . command) outlives the vehicle.
            ;; The first decrement from 15 happens on the contact walk.
            (when (positive? (ref spec 'hit-command))
              (set! timers (cons (cons 14 (ref spec 'hit-command)) timers))))
          (let ((batch (grid-traffic-batch roms window projection obj #f)))
            (when batch (vector-push! out batch)))
          (when timed? (advance-traffic-animation! roms obj))))
      (let count ((rest callbacks) (vehicles 0))
        (if (null? rest)
            (dispatch-traffic! schedule travel vehicles spawn!)
            (count (cdr rest) (if (pair? (car rest)) vehicles (+ vehicles 1)))))
      (for-each
        (lambda (item)
          (cond ((pair? item)
                 (if (= (car item) 1) (command! (cdr item))
                     (set! live (cons (cons (- (car item) 1) (cdr item)) live))))
                (else
                 (when (step-traffic! schedule item travel distance goal? command!) (visible! item))
                 (when (ref item 'active?) (set! live (cons item live))))))
        callbacks)
      (setf! cabinet 'traffic-callbacks
             (append (reverse live) (reverse leaders) (reverse timers) (reverse followers))))))

(define (update-grid-traffic! cabinet roms window projection driver pitch)
  (let ((out (vector)))
    (update-grid-traffic-into! cabinet roms window projection driver pitch out)
    out))

(define (emit-mid-traffic-batches! cabinet roms window mid-projection half-back? out)
  (for-each
    (lambda (item)
      (when (and (not (pair? item)) (ref item 'active?))
        (let ((batch (grid-traffic-batch roms window mid-projection item half-back?)))
          (when batch (vector-push! out batch)))))
    (ref cabinet 'traffic-callbacks)))

(define (interpolate-grid-shot prev curr)
  (let ((c0 (ref prev 'camera)) (c1 (ref curr 'camera)))
    (if (> (abs (- (ref c1 'first) (ref c0 'first))) 16)
        curr
        (let ((mid-cam (RoadCamera (* 0.5 (+ (ref c0 'x) (ref c1 'x)))
                                   (* 0.5 (+ (ref c0 'y) (ref c1 'y)))
                                   (* 0.5 (+ (ref c0 'z) (ref c1 'z)))
                                   (interpolate-angle (ref c0 'pitch) (ref c1 'pitch) 0.5 1.0)
                                   (interpolate-angle (ref c0 'yaw) (ref c1 'yaw) 0.5 1.0)
                                   (floor (* 0.5 (+ (ref c0 'first) (ref c1 'first)))))))
          (GridShot mid-cam (ref curr 'near) (ref curr 'far) (ref curr 'horizon)
                    (interpolate-angle (ref prev 'yaw) (ref curr 'yaw) 0.5 1.0)
                    (interpolate-angle (ref prev 'pitch) (ref curr 'pitch) 0.5 1.0)
                    (* 0.5 (+ (ref prev 'origin) (ref curr 'origin)))
                    (ref curr 'frac))))))

(define (interpolate-grid-entry prev-car entry)
  (let ((car (ref entry 'car)))
    (if (or (not prev-car) (not (= (ref prev-car 'number) (ref car 'number))))
        entry
        (GridEntry (GridCar (* 0.5 (+ (ref prev-car 'x) (ref car 'x)))
                            (* 0.5 (+ (ref prev-car 'y) (ref car 'y)))
                            (* 0.5 (+ (ref prev-car 'z) (ref car 'z)))
                            (ref car 'number) (ref car 'body) (ref car 'frame)
                            (ref car 'distance) (ref car 'lateral) (ref car 'travel))
                   (ref entry 'label?) (ref entry 'braking?) (ref entry 'wheels)))))

;; Both lists use the vehicle walk's projection. Only the grouped
;; rectangles can differ; neither list borrows the mutable road points.
(define (prepare-grid-lists! cabinet shot timer elapsed braking? created)
  (let* ((roms (ref cabinet 'roms)) (program (ref roms 'program))
         (received (ref cabinet 'received)) (received-car (ref received 'car))
         (motion (ref received 'launch))
         (projection (ref (ref cabinet 'renderer) 'projection))
         (radio (ref cabinet 'radio)) (race (ref cabinet 'received-race))
         (hud (if (ref (ref cabinet 'samples) 'demo?)
                  (attract-demo-hud roms elapsed)
                  (grid-hud-batches! (ref cabinet 'hud) roms (ref cabinet 'number) (ref cabinet 'vehicle)
                                     timer elapsed race (ref cabinet 'stage) (ref received-car 'distance)
                                     (eqv? 0 (ref cabinet 'timeout)) (ref cabinet 'goal))))
         (wheels (if motion
                     (let ((next (advance-grid-wheels roms (ref received-car 'number)
                                                      (ref cabinet 'wheels) motion
                                                      (ref received-car 'body))))
                       (setf! cabinet 'wheels next)
                       next)
                     (ref cabinet 'wheels)))
         ;; 0x9c9b: while not launched (+0x31c clear) and timer >= 60, self gets the 1P label.
         (entry (GridEntry received-car (and (positive? timer) (>= timer 60)) braking? wheels))
         (traffic-active? (or (zero? timer) (and (ref (ref cabinet 'samples) 'demo?) (positive? elapsed))))
         (view (ref (ref cabinet 'renderer) 'view))
         (window (ref cabinet 'window))
         (scenery (ref cabinet 'scenery))
         (prev-shot (ref cabinet 'prev-shot))
         (prev-car (ref cabinet 'prev-car))
         (mid-shot (if prev-shot (interpolate-grid-shot prev-shot shot) shot))
         (mid-entry (if prev-shot (interpolate-grid-entry prev-car entry) entry))
         (mid-proj (if prev-shot
                       (let ((mp (ref cabinet 'mid-projection)))
                         (project-road! mp roms window
                                        (ref mid-shot 'camera) (ref mid-shot 'near) (ref mid-shot 'far))
                         mp)
                       projection))
         (primary-scenery (vector))
         (companion-scenery (vector))
         (titles (if radio (ref radio 'titles) '())))
    (unless (null? (ref view 'panorama-sprites))
      (let ((pos (ref cabinet 'position)))
        (emit-panorama-sprite-batches!
          view (ref cabinet 'pending)
          (if (zero? elapsed) (ref cabinet 'limit)
              (grid-road-limit (ref (ref cabinet 'road) 'previous)))
          (+ (ref pos 'distance) (/ (ref pos 'progress) 32768.0))
          primary-scenery companion-scenery)))
    (when (> elapsed 1)
      (step-grid-scenery! scenery roms (ref projection 'first) timer (ref cabinet 'position)
                          (ref (ref cabinet 'vehicle) 'speed) (ref race 'remaining)
                          created (ref cabinet 'sound))
      (emit-grid-scenery-batches! scenery roms window projection timer created #f primary-scenery)
      (emit-grid-scenery-batches! scenery roms window mid-proj timer created #t companion-scenery)
      (commit-scenery-hud-history! scenery))
    (when traffic-active?
      (update-grid-traffic-into! cabinet roms window projection
                                 received-car (ref (ref shot 'camera) 'pitch) primary-scenery)
      (emit-mid-traffic-batches! cabinet roms window mid-proj (if prev-shot #t #f) companion-scenery))
    (setf! cabinet 'prev-shot shot)
    (setf! cabinet 'prev-car received-car)
    (let ((primary-root (GridSprites shot entry (ref projection 'clips) hud primary-scenery titles))
          ;; Use projection's clips (not mid-proj's) so integer hill-crest clip depths
          ;; never oscillate between adjacent road samples on alternating 60 Hz frames.
          (mid-root (GridSprites mid-shot mid-entry (ref projection 'clips) hud companion-scenery titles))
          (prev-root (ref cabinet 'prev-root)))
      (setf! cabinet 'prev-root primary-root)
      ;; 0x12554: scenery collision check against active grouped scenery.
      (let ((crash (ref cabinet 'crash)))
        (when (and (zero? timer) (not (ref crash 'active?)) (zero? (ref crash 'cooldown))
                   (not (ref crash 'pending-hit)))
          (let loop ((objs (ref (ref cabinet 'scenery) 'objects)))
            (when (and (not (null? objs)) (not (ref crash 'pending-hit)))
              (when (scenery-contact? program (ref cabinet 'window) received (car objs))
                (setf! crash 'pending-hit 'scenery))
              (loop (cdr objs))))))
      ;; New objects join collision processing on the following walk.
      (unless (null? created)
        (let ((scenery (ref cabinet 'scenery)))
          (setf! scenery 'objects (append (ref scenery 'objects) created))))
      (when radio (walk-grid-titles! radio roms))
      ;; Phase alignment with grid-interrupt!:
      ;; - VBLANK A (companion) displays tables[P] (walk N-1 road) + saved scroll (walk N-1) -> prev-root (t=0.0).
      ;; - VBLANK B (primary) displays tables[P+1] (midpoint road) + mid-scroll -> mid-root (t=0.5).
      (setf! cabinet 'companion (or prev-root primary-root))
      (setf! cabinet 'group (if prev-root mid-root primary-root)))))

;; 0xde37..0xdeb2 and 0xdf79..0xe007: solo fork handshake & stage time award.
(define (advance-fork-handshake! cabinet program received)
  (when (not (= (ref cabinet 'received-fork) (ref cabinet 'seen-fork)))
    (setf! cabinet 'seen-fork (ref cabinet 'received-fork))
    (let* ((choice (road-side (ref (ref received 'car) 'lateral)))
           (current-section (ref (ref (ref cabinet 'window) 'section) 'number))
           (dest (ref program (+ 59455 (* 2 current-section) choice)))
           (award (+ (ref program (+ 59423 dest)) (ref cabinet 'adjustment)))
           (race (ref cabinet 'race)))
      (setf! cabinet 'event-choice choice)
      (setf! cabinet 'outgoing-event (+ 1 (ref cabinet 'outgoing-event)))
      (when (and (< (ref cabinet 'stage) 5) race)
        (setf! cabinet 'race (GridRace (+ (ref race 'remaining) (* 30 award)) (ref race 'elapsed)
                                      (quotient (ref race 'elapsed) 10))))))
  (when (not (= (ref cabinet 'received-event) (ref cabinet 'seen-event)))
    (setf! cabinet 'seen-event (ref cabinet 'received-event))
    (when (ref cabinet 'pending-fork?)
      (let* ((choice (ref cabinet 'received-choice)) (window (ref cabinet 'window))
             (source (ref (ref window 'section) 'number))
             (dest (choose-road! window choice))
             (view (ref (ref cabinet 'renderer) 'view)))
        (setf! (ref cabinet 'choices) (ref cabinet 'stage) choice)
        (setf! cabinet 'fork-choice choice)
        (setf! cabinet 'next-section dest)
        (setf! cabinet 'stage (+ 1 (ref cabinet 'stage)))
        (setf! (ref cabinet 'route) (ref cabinet 'stage) dest)
        (setf! cabinet 'pending-fork? #f)
        ;; 0x10280 creates 0xcd28. In first place, 0xcd40 requests
        ;; message 51 only when the previous panel sequence has ended.
        (let ((panel (ref cabinet 'panel)))
          (unless (or (ref (ref cabinet 'samples) 'demo?) (ref panel 'sequence))
            (enqueue-sound-command! (ref cabinet 'sound) (start-panel-message! panel program 51))))
        ;; 0x10236..0x10274 announces the turn before the connector is generated.
        (upload-direct-section-palette! (writable-palette! view) (ref cabinet 'roms) dest)
        (begin-panorama-turn! view (+ (* 2 source) choice) choice)))))

;; 0x7b3f: pitch-based body offset (0..5) for crash/spinout entry at 0x8175.
(define (crash-pitch-offset samples received)
  (let* ((slot (ref (ref samples 'slots) (ref received 'slot)))
         (pitch (if slot (ref (ref slot 'camera) 'pitch) 232.0))
         (delta (wrap-signed-angle (- pitch 176 (ref received 'reference)))))
    (min 5 (max 0 (floor (/ delta 48.0))))))

;; 0x7f87, 0x7fb3 (scenery), 0x8029 (traffic), 0x8150 (state-5 entry).
(define (enter-grid-crash! cabinet roms hit)
  (let* ((program (ref roms 'program)) (crash (ref cabinet 'crash))
         (vehicle (ref cabinet 'vehicle)) (position (ref cabinet 'position))
         (table (ref crash 'table)) (rank-bonus (rom-u16 program 33426))
         (pitch-off (crash-pitch-offset (ref cabinet 'samples) (ref cabinet 'received))))
    (define (impact! entry direction speed lateral)
      (let ((body (+ (rom-u16 program (+ entry (* 2 direction))) pitch-off)))
        (setf! crash 'speed-offset speed)
        (setf! crash 'lateral-offset lateral)
        (setf! crash 'vertical-vel (signed-half (rom-u16 program (+ entry 10))))
        (setf! crash 'vertical-pos 0)
        (setf! crash 'active? #t)
        ;; 0x8159..0x816a: the queue takes only the low byte. State 5
        ;; counts down the high byte's delay starting on this same walk.
        (enqueue-sound-command! (ref cabinet 'sound) (ref program (+ entry 12)))
        (setf! crash 'follow-up (ref program (+ entry 13)))
        (setf! crash 'delay 10)
        (begin-grid-crash! (ref cabinet 'samples) roms body)))
    (if (eq? hit 'scenery)
        (let* ((speed (min 65535 (ref vehicle 'speed)))
               (idx (bitwise-and (min 496 (+ (quotient speed 128) rank-bonus)) 496))
               (entry (+ table idx))
               (dir (if (negative? (ref position 'lateral)) 1 0)))
          (impact! entry dir (floor (/ (* (rom-u16 program (+ entry 4)) (- speed)) 256))
                   (signed-half (rom-u16 program (+ entry 6 (* 2 dir))))))
        (let* ((spec (ref hit 'spec))
               (hw (road-half-width (road-point (ref cabinet 'window) (ref position 'course-distance))))
               (r0 (* 2 (ref position 'lateral)))
               (r1 (* 2 (+ (* (ref spec 'side) hw) (ref spec 'lateral))))
               (r2 (* 2 (ref vehicle 'steering)))
               (r4 (- (* 256 (ref hit 'speed)) (ref vehicle 'speed)))
               (mag (quotient (if (negative? r4) (* -2 r4) r4) 256))
               (mass (ref spec 'mass))
               (own-mass (rom-u16 program (+ 33444 (* 2 (ref cabinet 'number)))))
               (idx (bitwise-and (min 496 (+ (quotient (* mag mass) own-mass) rank-bonus)) 496))
               (entry (+ table idx))
               (diff (+ (- r0 r1) (* -2 r2)))
               (dir (if (positive? diff) 1 0)))
          (impact! entry dir
                   (floor (/ (* (floor (/ (* (rom-u16 program (+ entry 14)) r4) 256)) mass) 256))
                   (quotient (* (floor (/ (* (signed-half (rom-u16 program (+ entry 8))) diff) 128)) mass) own-mass))))))

;; 0x819d..0x8291: state-5 crash/spinout decay, vertical bounce, and exit.
(define (update-grid-crash! cabinet)
  (let ((crash (ref cabinet 'crash)) (sound (ref cabinet 'sound)))
    (when (positive? (ref crash 'delay))
      (setf! crash 'delay (- (ref crash 'delay) 1))
      (when (and (zero? (ref crash 'delay)) (positive? (ref crash 'follow-up)))
        (enqueue-sound-command! sound (ref crash 'follow-up))))
    (if (not (ref (ref cabinet 'samples) 'crash-active?))
        (begin
          (setf! crash 'active? #f)
          (setf! crash 'cooldown 15)
          (setf! crash 'speed-offset 0)
          (setf! crash 'lateral-offset 0)
          (setf! crash 'vertical-vel 0)
          (setf! crash 'vertical-pos 0))
        (let* ((lat (quotient (* (ref crash 'lateral-offset) (ref crash 'lateral-decay)) 256))
               (spd (quotient (* (ref crash 'speed-offset) (ref crash 'speed-decay)) 256))
               (grav (ref crash 'gravity))
               (vel (- (ref crash 'vertical-vel) grav))
               (old-y (ref crash 'vertical-pos))
               (new-y (+ old-y vel)))
          (setf! crash 'lateral-offset lat)
          (setf! crash 'speed-offset spd)
          (if (not (eq? (negative? new-y) (negative? old-y)))
              (begin
                (setf! crash 'vertical-vel (quotient (* (+ vel grav) (ref crash 'restitution)) -256))
                (setf! crash 'vertical-pos 0)
                (unless (zero? (ref crash 'vertical-vel)) (enqueue-sound-command! sound 49)))
              (begin
                (setf! crash 'vertical-vel vel)
                (setf! crash 'vertical-pos new-y)))))))

;; 0x74ae..0x7639: Stage 5 GOAL run-out, victory body (0x978c), and 90-walk hold.
(define (update-grid-goal! cabinet roms)
  (let* ((program (ref roms 'program)) (goal (ref cabinet 'goal))
         (vehicle (ref cabinet 'vehicle)) (position (ref cabinet 'position))
         (phase (ref goal 'phase)) (stop (make-driver-input)))
    (define (approach-goal-speed! target)
      (setf! vehicle 'speed (approach (ref vehicle 'speed) target 16)))
    (define (goal-steer-wheel)
      (let ((diff (- (ref position 'lateral) (ref goal 'target-lat))))
        (cond ((> diff 8) 160) ((< diff -8) 96) (else 128))))
    (cond ((eq? phase 'none)
           ;; 0x6d6 advances the leader before 0x7499 sends the sixth
           ;; crossing. 0xde70 divides that clock before the next increment.
           (setf! goal 'centiseconds (quotient (next-grid-elapsed (ref cabinet 'race)) 10))
           (setf! goal 'phase 'runout)
           (setf! goal 'target-dist (+ (ref position 'course-distance) (rom-u16 program 38860)))
           (setf! goal 'target-lat (signed-half (rom-u16 program 38862)))
           (setf! goal 'target-speed (rom-u16 program 38864))
           (update-grid-goal! cabinet roms))
          ((eq? phase 'runout)
           (if (>= (ref position 'course-distance) (ref goal 'target-dist))
               (begin
                 (setf! goal 'phase 'braking)
                 (setf! goal 'target-speed 0)
                 (begin-grid-crash! (ref cabinet 'samples) roms
                                    (rom-u16 program (+ 38796 (* 2 (ref cabinet 'number)))))
                 (update-grid-goal! cabinet roms))
               (begin
                 (approach-goal-speed! (ref goal 'target-speed))
                 (setf! stop 'accelerator 64)
                 (setf! stop 'wheel (goal-steer-wheel))
                 stop)))
          ((eq? phase 'braking)
           (approach-goal-speed! 0)
           (if (zero? (ref vehicle 'speed))
               (begin
                 (setf! goal 'phase 'hold)
                 (setf! goal 'hold 90)
                 (setf! stop 'brake 128)
                 stop)
               (begin
                 (setf! stop 'accelerator 64)
                 (setf! stop 'wheel (goal-steer-wheel))
                 stop)))
          (else
           (when (positive? (ref goal 'hold))
             (setf! goal 'hold (- (ref goal 'hold) 1))
             (when (zero? (ref goal 'hold)) (setf! goal 'done? #t)))
           (setf! stop 'brake 128)
           stop))))

;; 0xb805..0xb83d: off-road if either wheel edge exceeds road half-width.
(define (driver-off-road? window position vehicle)
  (let ((half-width (road-half-width (road-point window (ref position 'course-distance))))
        (car-half (ref (ref vehicle 'tuning) 'half-width))
        (lateral (ref position 'lateral)))
    (or (> (+ lateral car-half) half-width)
        (< (- lateral car-half) (- half-width)))))

;; 0xc95c, 0xca0c..0xca36: the received clock affects the next vehicle
;; walk. A checkpoint can restore control after zero. 0x73a0 checks for
;; a goal even while coasting; 0x73ed tests speed before movement.
(define (next-grid-timeout cabinet goal?)
  (let ((wait (ref cabinet 'timeout)))
    (cond (goal? #f)
          ((eqv? wait 0) 0)
          ((positive? (ref (ref cabinet 'received-race) 'remaining)) #f)
          ((or (not wait) (ref (ref cabinet 'crash) 'active?)) 180)
          ((zero? (ref (ref cabinet 'vehicle) 'speed)) 0)
          (else (- wait 1)))))

;; One 30 Hz simulation walk of the solo player. 0x6ca copies the
;; previous walk's outgoing record and race clock into received first.
(define (walk-grid! cabinet input)
  (unless (eq? 'walk (ref cabinet 'half))
    (error "OutRunners grid still waiting for interrupt"))
  (let* ((roms (ref cabinet 'roms)) (program (ref roms 'program))
         (samples (ref cabinet 'samples)) (demo? (ref samples 'demo?))
         (received (receive-grid! cabinet))
         (window (ref cabinet 'window)) (timer (ref cabinet 'timer))
         (vehicle (ref cabinet 'vehicle)) (position (ref cabinet 'position))
         (pressed (ref input 'pressed)) (accelerator (ref input 'accelerator))
         (launch? (eqv? timer 1)) (moving? (eqv? timer 0)) (driving? (or launch? moving?))
         ;; 0x101dd copies the writer index. 0xcb48 compares it with +0x44,
         ;; which includes the starting depth, not travel since launch (+0x42).
         (goal? (and (ref window 'finish)
                     (>= (ref position 'course-distance) (ref window 'finish)))))
    ;; In solo play the last received clock is the player's result. The
    ;; runout must not turn a finish into a timeout (0x74ae, 0xc956).
    (when (and moving? (not goal?))
      (advance-fork-handshake! cabinet program received)
      (setf! cabinet 'race (advance-grid-race (ref cabinet 'race))))
    (when (not timer)
      (setf! cabinet 'race (GridRace (* 30 (ref cabinet 'seconds)) 0 0)))
    ;; 0xa30c samples all three controls. 0x72f9 forces only brake
    ;; and wheel. At zero speed 0xacec still uses the original pedal.
    (let ((off-road? #f) (effective-brake (ref input 'brake)))
      (cond (driving?
             (unless (or moving? (and (eqv? (ref samples 'elapsed) (if demo? 6 147))
                                      (not (ref received 'launch))))
               (error "OutRunners launch requires stationary record"))
             (set! off-road? (driver-off-road? window position vehicle))
             (let* ((crash (ref cabinet 'crash))
                    (timeout? (and (not goal?) (ref cabinet 'timeout)))
                    (finished? (or goal? timeout?)))
               (when moving? (setf! cabinet 'timeout (next-grid-timeout cabinet goal?)))
               (if (ref crash 'active?)
                   (update-grid-crash! cabinet)
                   (begin
                     (when (positive? (ref crash 'cooldown))
                       (setf! crash 'cooldown (- (ref crash 'cooldown) 1)))
                     (when (and (not finished?) (ref crash 'pending-hit))
                       (let ((hit (ref crash 'pending-hit)))
                         (setf! crash 'pending-hit #f)
                         (enter-grid-crash! cabinet roms hit)
                         (update-grid-crash! cabinet)))))
               (let ((effective-input
                      (cond (goal? (update-grid-goal! cabinet roms))
                            ((ref crash 'active?) (make-driver-input))
                            (timeout?
                             ;; 0x73a7..0x73c2: TIME OVER applies per-variant brake at 0x979c.
                             (let ((stop (make-driver-input))
                                   (variant (+ (* 2 (ref cabinet 'number)) (ref cabinet 'transmission))))
                               (setf! stop 'brake (ref program (+ 38812 variant)))
                               stop))
                            (else input))))
                 (set! effective-brake (ref effective-input 'brake))
                 (move-driver! roms vehicle position effective-input window
                               (DrivingEffects 0 off-road? (ref crash 'speed-offset)
                                               (ref crash 'lateral-offset) (ref crash 'active?) (or demo? finished?)))
                 (when (positive? (ref crash 'vertical-pos))
                   (setf! position 'y (+ (ref position 'y) (ref crash 'vertical-pos))))))
             (setf! cabinet 'driving-walks (+ (ref cabinet 'driving-walks) 1)))
            (timer
             (let* ((tuning (ref vehicle 'tuning))
                    (gear (ref (ref tuning 'gears) (ref vehicle 'gear)))
                    (force (drive-force program tuning gear 0 accelerator 255 0 #f)))
               (update-engine! vehicle gear force accelerator 0))))
      (let* ((launch (and driving? (grid-launch vehicle position (ref samples 'feedback) off-road?)))
             (braking? (or (not driving?) (positive? (ref program (+ 44855 effective-brake)))))
             ;; 0x7aa7: grid-steering-frame reads r20:96 (turn), not r20:2e (steering = turn + bend).
             (pass (sample-grid! samples roms window position (ref cabinet 'number)
                                 received (ref vehicle 'turn) launch braking?))
             (shot (ref pass 'shot)) (elapsed (ref samples 'elapsed))
             ;; 0x7278 uses the short immediate 8; 0x7285 replaces it only for players.
             (remaining (cond (timer (max 0 (- timer 1))) (demo? 8) (else (rom-u16 program 29320))))
             (created '()))
        ;; 0x335e calls 0x10978, which clears pending scroll only.
        (unless timer (setf! cabinet 'pending (BackgroundScroll 0 0)))
        (setf! cabinet 'outgoing (ref pass 'outgoing))
        (when (and driving? (not (ref cabinet 'pending-fork?)))
          (let ((status (extend-road! window (road-generation-end position))))
            (cond ((eq? status 'fork)
                   (setf! cabinet 'pending-fork? #t)
                   (setf! cabinet 'outgoing-fork (+ 1 (ref cabinet 'outgoing-fork))))
                  ((eq? status 'end) #f)
                  ((not (eq? status 'ready))
                   (error "Unresolved OutRunners road status")))))
        (setf! cabinet 'timer remaining)
        (when elapsed
          (unless shot (error "Unwritten OutRunners grid camera"))
          (if (zero? elapsed)
              (begin
                ;; 0x16e9c resets the shared phase. The panorama runs on
                ;; this walk but the first road scan waits until 0x16d96.
                (setf! cabinet 'phase 0)
                (project-road! (ref (ref cabinet 'renderer) 'projection) roms window
                               (ref shot 'camera) (ref shot 'near) (ref shot 'far))
                (let ((view (ref (ref cabinet 'renderer) 'view)))
                  (step-panorama! view (ref shot 'yaw))
                  (setf! cabinet 'pending (grid-background-scroll view shot (ref cabinet 'limit)))))
              (setf! cabinet 'pending (write-grid-road! (ref cabinet 'road) (ref cabinet 'renderer)
                                                       window shot (ref cabinet 'phase))))
          ;; 0x12984 installs the directory. Dispatch uses the writer's
          ;; section index, not the distance in the selected camera.
          (if (zero? elapsed)
              (setf! cabinet 'scenery (make-grid-scenery program (ref (ref window 'section) 'number)))
              (set! created (dispatch-grid-scenery! (ref cabinet 'scenery) roms window
                                                    (ref cabinet 'next-section) (ref cabinet 'fork-choice)
                                                    (ref cabinet 'number))))
          (advance-scenery-events! cabinet)
          ;; 0xc390 only initializes. 0xc3c4 sees latched edges after
          ;; the vehicle has already sampled the previous gear.
          (when (positive? elapsed) (shift-gear! vehicle pressed))
          (unless demo?
            (when launch? (setf! cabinet 'radio (make-grid-radio program (ref cabinet 'number))))
            (when driving?
              (let ((radio (ref cabinet 'radio)))
                (if (or goal? (eqv? 0 (ref cabinet 'timeout)))
                    (setf! radio 'commands '())
                    (update-grid-radio! radio roms pressed (ref cabinet 'panel)
                                        (ref cabinet 'next-section) (ref (ref cabinet 'scenery) 'stage)
                                        (ref cabinet 'sound))))))
          ;; 0xcb61..0xcc2f: first place uses message 52. Both sixty-walk
          ;; timers decrement immediately on entry, including the second.
          (when (and goal? (not demo?))
            (let* ((goal (ref cabinet 'goal)) (age (+ 1 (ref goal 'age))))
              (setf! goal 'age age)
              (cond ((= age 1)
                     (setf! (ref cabinet 'sound) 'music-fade 127)
                     (enqueue-sound-command! (ref cabinet 'sound)
                                             (start-panel-message! (ref cabinet 'panel) program 52)))
                    ((= age 119)
                     (append-grid-title! (ref cabinet 'radio) 54042)
                     (enqueue-sound-command! (ref cabinet 'sound) 16)))))
          (prepare-grid-lists! cabinet shot remaining elapsed braking? created)
          (unless demo?
            (update-grid-panel! (ref cabinet 'panel) program remaining (zero? elapsed)
                                (ref cabinet 'radio) (ref (ref cabinet 'received-race) 'elapsed))))
        ;; 0x1219c (init) / 0x121e8 (per-walk RPM) / 0x1222f (surface SFX) / 0x12124 (commands).
        (let ((sq (ref cabinet 'sound)))
          (if (not timer)
              (init-engine-sound! sq program (ref cabinet 'number) (ref cabinet 'transmission))
              (update-engine-sound! sq (ref vehicle 'revs)))
          (set-surface-sfx! sq
            (cond ((not driving?) 0)
                  ((ref vehicle 'sliding?) 3)
                  ((and (positive? (ref vehicle 'force)) (ref vehicle 'slipping?)) 1)
                  ((and (positive? (ref vehicle 'speed)) off-road?) 2)
                  (else 0)))
          (when (ref pass 'cue) (enqueue-sound-command! sq (ref pass 'cue)))
          (when elapsed
            (let ((cmd (ref (ref cabinet 'panel) 'command)))
              (when cmd (enqueue-sound-command! sq cmd)))
            (when (ref cabinet 'radio)
              (for-each (lambda (c) (enqueue-sound-command! sq c))
                        (ref (ref cabinet 'radio) 'commands)))))
        (setf! cabinet 'copied? #f)
        (setf! cabinet 'half 'vblank-a)
        pass))))
