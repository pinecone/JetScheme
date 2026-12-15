;; The Japanese program stores object initialization routines as pointers.
;; Translate those at load time; no program addresses drive the simulation.
(define TrafficSpec (struct 'TrafficSpec '(behavior model palette mode field44 y side lateral speed mass box
                                         pass-command hit-command)))
(define TrafficEvent (struct 'TrafficEvent '(position minimum duration spacing members)))
(define TrafficSchedule (struct 'TrafficSchedule '(events index base difficulty lookahead)))
(define TrafficObject
  (struct 'TrafficObject '(spec ahead position fraction speed remaining slowing? frame delay anim-remaining
                           screen-x hit-step active? passed? previous)))

(define (traffic-spec program offset behavior)
  ;; 0x13b6c and 0x13e24: a model pointer, signed side and lateral
  ;; displacement, then the initial increment in 1/128 position units.
  (let* ((model-addr (rom-u32 program offset))
         (model (rom-u16 program model-addr))
         (palette (rom-u16 program (+ model-addr 2)))
         (mode (cond ((eq? behavior 'moving) 11)
                     ((= model 357) 4)
                     (else 5)))
         (field44 (cond ((eq? behavior 'moving) -1)
                        ((= model 357) 2)
                        ((or (= model 600) (= model 389)) 0)
                        (else 1)))
         (y (if (and (not (eq? behavior 'moving)) (= model 357)) -704 0))
         (box (and (not (zero? (rom-u32 program (+ model-addr 8))))
                   (vector (signed-half (rom-u16 program (+ model-addr 8)))
                           (signed-half (rom-u16 program (+ model-addr 10)))
                           (signed-half (rom-u16 program (+ model-addr 12)))
                           (signed-half (rom-u16 program (+ model-addr 14)))))))
    (TrafficSpec behavior model palette mode field44 y
                 (signed-half (rom-u16 program (+ offset 4)))
                 (signed-half (rom-u16 program (+ offset 6)))
                 (rom-u16 program (+ offset 8))
                 (rom-u16 program (+ model-addr 6)) box
                 (ref program (+ model-addr 4)) (ref program (+ model-addr 5)))))

(define (traffic-event program offset)
  (let* ((position (rom-u16 program offset))
         (minimum (rom-u16 program (+ offset 2)))
         (routine (rom-u32 program (+ offset 4)))
         (duration (rom-u32 program (+ offset 8)))
         (params (rom-u32 program (+ offset 12)))
         (members (vector)))
    (define (single behavior)
      (vector-push! members (traffic-spec program params behavior))
      (TrafficEvent position minimum duration 0 members))
    ;; 0x13b0a and 0x13dc2: a spacing, a NUL-terminated vector of
    ;; follower pointers and an inline leader. Each follower is positioned
    ;; relative to the preceding member, not to the leader.
    (define (group leader follower)
      (vector-push! members #f)
      (let loop ((entry (+ params 4)))
        (let ((address (rom-u32 program entry)))
          (if (zero? address)
              (setf! members 0 (traffic-spec program (+ entry 4) leader))
              (begin
                (vector-push! members (traffic-spec program address follower))
                (loop (+ entry 4))))))
      (TrafficEvent position minimum duration (rom-u32 program params) members))
    (cond ((= routine 80727) (single 'moving))
          ((= routine 81253) (single 'alternate))
          ((= routine 81423) (single 'timed))
          ((= routine 80650) (group 'moving 'moving))
          ((= routine 81346) (group 'timed 'alternate))
          (else (error "Unknown OutRunners traffic initializer")))))

(define (traffic-tables program)
  ;; Japan 0x2e1f0: 32 lists of 16-byte records. The final marker is
  ;; four bytes, not a padded record. List 21 is deliberately read in ROM
  ;; order: the entry at 512 follows one at 1376.
  (let ((tables (make-vector 32 #f)))
    (let lists ((index 0))
      (when (< index 32)
        (let* ((slot (+ 188912 (* 4 index)))
               (start (rom-u32 program slot))
               (end (if (= index 31) 199520 (rom-u32 program (+ slot 4))))
               (events (vector)))
          (unless (and (>= start 189040) (<= end 199520) (<= (+ start 4) end)
                       (zero? (modulo (- end start 4) 16))
                       (= (rom-u32 program (- end 4)) 4294934528))
            (error "Invalid OutRunners traffic list"))
          (let records ((offset start))
            (when (< offset (- end 4))
              (vector-push! events (traffic-event program offset))
              (records (+ offset 16))))
          (setf! tables index events))
        (lists (+ index 1))))
    tables))

;; 0x139ec..0x13a37: single-entrant difficulty is 8 - 1 + settings.difficulty.
;; The halfword shifted by seven is also saved once, not read each tick.
(define (make-traffic-schedule tables section settings range-units)
  (TrafficSchedule (ref tables section) 0 0
                   (bitwise-and (+ 7 (ref settings 'difficulty)) 255)
                   (arithmetic-shift (bitwise-and range-units 65535) -7)))

(define (change-traffic-section! schedule tables section base)
  (setf! schedule 'events (ref tables section))
  (setf! schedule 'index 0)
  (setf! schedule 'base base))

(define (traffic-group event position)
  (let* ((members (ref event 'members))
         (objects (make-vector (vector-length members) #f)))
    (let loop ((index 0) (at position) (ahead #f))
      (when (< index (vector-length members))
        (let* ((spec (ref members index))
               (object (TrafficObject spec ahead at 0 (ref spec 'speed) (ref event 'duration) #f 0 0 0 0 0 #t #f #f)))
          (setf! objects index object)
          (loop (+ index 1) (signed-half (- at (ref event 'spacing))) object))))
    objects))

;; 0x13dbf rejoins 0x13be2: only the first crossing updates duration
;; or braking for alternate traffic. 0x13f16 repeats both for timed
;; traffic. Speed is sampled once, before any of those crossings.
(define (move-traffic! object)
  (let ((behavior (ref (ref object 'spec) 'behavior)))
    (let loop ((distance (+ (ref object 'fraction) (ref object 'speed))) (first? #t))
      (if (< distance 128)
          (setf! object 'fraction distance)
          (begin
            (setf! object 'position (signed-half (+ (ref object 'position) 1)))
            (when (or (eq? behavior 'timed) (and first? (eq? behavior 'alternate)))
              (if (ref object 'slowing?)
                  (setf! object 'speed (max 0 (- (ref object 'speed) 1)))
                  (begin
                    (setf! object 'remaining (- (ref object 'remaining) 1))
                    (when (zero? (ref object 'remaining))
                      (setf! object 'slowing? #t)))))
            (loop (- distance 128) #f))))))

;; 0x13c45..0x13cff runs before projection. ADDCB uses the carry from
;; the halfword sum for heading, but the last shifted bit for slope.
(define (orient-traffic! program object viewer target pitch)
  (define (difference field)
    (signed-half (* 16 (- (ref viewer field) (ref target field)))))
  (let* ((turn (arithmetic-shift (difference 'heading) -6))
         (across (arithmetic-shift (ref object 'screen-x) -2))
         (sum (+ (bitwise-and turn 65535) (bitwise-and across 65535)))
         (angle (- (modulo (+ sum (quotient sum 65536) 16 128) 256) 128))
         (tilt (arithmetic-shift (signed-half (* pitch 16)) -2))
         (grade (signed-half (+ (difference 'slope) tilt)))
         (row (arithmetic-shift (+ grade 512) -10))
         (step (ref object 'hit-step))
         (shift (if (zero? step) 0 (ref program (+ 81841 step)))))
    (setf! object 'frame (modulo (+ (min 27 (max 4 angle)) (* 32 (min 3 (max 0 row))) shift) 256))
    (when (positive? step)
      (setf! object 'hit-step (if (= step 20) 0 (+ step 1))))))

;; 0x13abe..0x13b09 and 0x13f95 for one entrant: unsigned interval
;; (viewer - lookahead, viewer + lookahead]. 0x13f25 separately tests
;; the viewer before mode 5 draws.
(define (traffic-retained? schedule viewer-distance position)
  (let* ((radius (ref schedule 'lookahead))
         (upper (modulo (+ viewer-distance radius) 65536))
         (lower (modulo (- viewer-distance radius) 65536))
         (at (modulo position 65536)))
    (and (<= at upper) (> at lower))))

;; 0x13d23 and 0x13d44 test the predecessor before motion. An out-of-range
;; follower stays allocated but skips the pass, contact and drawing callbacks.
(define (step-traffic! schedule object travel distance goal? command!)
  (let ((ahead (ref object 'ahead)) (spec (ref object 'spec)))
    (define (skip!)
      (setf! object 'active? (and ahead (ref ahead 'active?)))
      #f)
    (cond ((and ahead (not (ref ahead 'active?))) (skip!))
          ;; 0x13bb9/0x13d78/0x13ec9: during runout test the old position.
          ((and goal? (> travel (- (ref object 'position) 8))) (skip!))
          (else
           (move-traffic! object)
           (let ((at (ref object 'position)))
             (if (not (traffic-retained? schedule travel at)) (skip!)
                 (begin
                   ;; 0x13c04: equality preserves the last side in either direction.
                   (when (and (not (eq? (ref spec 'behavior) 'timed))
                              (if (ref object 'passed?) (< distance at) (> distance at)))
                     (setf! object 'passed? (not (ref object 'passed?)))
                     (command! (ref spec 'pass-command)))
                   (and (<= travel at) (> travel (- at (ref schedule 'lookahead)))))))))))

;; Japan 0x13a8d..0x13abd: leave a future event pending. A due event
;; rejected for difficulty or capacity is consumed, never retried.
;; The dispatcher counts the leader only. Group initialization creates
;; followers separately, without another capacity test.
(define (dispatch-traffic! schedule position active-count spawn!)
  (let ((events (ref schedule 'events))
        (base (ref schedule 'base))
        (lookahead (ref schedule 'lookahead))
        (difficulty (ref schedule 'difficulty)))
    (let loop ((index (ref schedule 'index)) (count active-count))
      (if (= index (vector-length events))
          count
          (let* ((event (ref events index))
                 (at (signed-half (+ base (ref event 'position)))))
            (if (or (< at 0) (< position (signed-half (- at lookahead))))
                count
                (begin
                  (setf! schedule 'index (+ index 1))
                  (if (and (>= difficulty (ref event 'minimum)) (< count 32))
                      (begin (spawn! event at) (loop (+ index 1) (+ count 1)))
                      (loop (+ index 1) count)))))))))
