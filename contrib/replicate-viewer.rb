#!/usr/bin/env ruby
# frozen_string_literal: true

# git-replicate binary protocol viewer
# Reads binary frames from STDIN, prints a colorful streaming log view

module Colors
  RESET     = "\e[0m"
  BOLD      = "\e[1m"
  DIM       = "\e[2m"
  ITALIC    = "\e[3m"

  BLACK     = "\e[30m"
  RED       = "\e[31m"
  GREEN     = "\e[32m"
  YELLOW    = "\e[33m"
  BLUE      = "\e[34m"
  MAGENTA   = "\e[35m"
  CYAN      = "\e[36m"
  WHITE     = "\e[37m"

  BG_BLACK  = "\e[40m"
  BG_RED    = "\e[41m"
  BG_GREEN  = "\e[42m"
  BG_YELLOW = "\e[43m"
  BG_BLUE   = "\e[44m"
  BG_MAGENTA= "\e[45m"
  BG_CYAN   = "\e[46m"
  BG_WHITE  = "\e[47m"

  BRIGHT_BLACK   = "\e[90m"
  BRIGHT_RED     = "\e[91m"
  BRIGHT_GREEN   = "\e[92m"
  BRIGHT_YELLOW  = "\e[93m"
  BRIGHT_BLUE    = "\e[94m"
  BRIGHT_MAGENTA = "\e[95m"
  BRIGHT_CYAN    = "\e[96m"
  BRIGHT_WHITE   = "\e[97m"
end

class ReplicateViewer
  include Colors

  EVENT_TYPES = {
    0x01 => :stream_header,
    0x02 => :batch_start,
    0x03 => :ref_update,
    0x04 => :pack_add,
    0x05 => :object_in_pack,
    0x06 => :idx_blob,
    0x07 => :loose_object,
    0x08 => :batch_end,
    0x09 => :heartbeat,
    0x0A => :error,
    0x0B => :pack_data,
  }.freeze

  HASH_ALGOS = {
    1 => { name: 'sha1', size: 20 },
    2 => { name: 'sha256', size: 32 },
  }.freeze

  REF_FLAGS = {
    0x0001 => 'CREATE',
    0x0002 => 'DELETE',
    0x0004 => 'FORCE',
    0x0008 => 'ANNOTATED',
  }.freeze

  def initialize(input = $stdin)
    @input = input
    @input.binmode
    @hash_size = 20  # default to SHA1, updated by stream_header
    @hash_algo = 'sha1'
    @batch_start_time = nil
    @frame_count = 0
  end

  def run
    print_banner
    loop do
      frame = read_frame
      break unless frame
      @frame_count += 1
      handle_frame(frame)
    end
    print_footer
  rescue Interrupt
    puts "\n#{DIM}#{YELLOW}interrupted#{RESET}"
  rescue EOFError
    print_footer
  end

  private

  def print_banner
    puts "#{BOLD}#{MAGENTA}┌───────────────────────────────────────────┐#{RESET}"
    puts "#{BOLD}#{MAGENTA}│#{RESET}      #{BOLD}#{WHITE}git replicate#{RESET} #{DIM}protocol viewer#{RESET}      #{BOLD}#{MAGENTA}│#{RESET}"
    puts "#{BOLD}#{MAGENTA}└───────────────────────────────────────────┘#{RESET}"
    puts
  end

  def print_footer
    puts
    puts "#{DIM}━━━ stream ended (#{@frame_count} frames) ━━━#{RESET}"
  end

  def read_frame
    header = @input.read(8)
    return nil unless header && header.bytesize == 8

    length, event_type, flags, _reserved = header.unpack('N C C n')
    payload = length > 0 ? @input.read(length) : ''

    {
      length: length,
      event_type: event_type,
      event_name: EVENT_TYPES[event_type] || :unknown,
      flags: flags,
      payload: payload,
    }
  end

  def handle_frame(frame)
    case frame[:event_name]
    when :stream_header then handle_stream_header(frame)
    when :batch_start   then handle_batch_start(frame)
    when :batch_end     then handle_batch_end(frame)
    when :ref_update    then handle_ref_update(frame)
    when :pack_add      then handle_pack_add(frame)
    when :pack_data     then handle_pack_data(frame)
    when :idx_blob      then handle_idx_blob(frame)
    when :heartbeat     then handle_heartbeat(frame)
    when :error         then handle_error(frame)
    when :object_in_pack then handle_object_in_pack(frame)
    else
      handle_unknown(frame)
    end
  end

  def handle_stream_header(frame)
    data = frame[:payload]
    version = data.unpack1('C')
    hash_id = data.unpack1('xC')
    features = data.unpack1('xxN')
    repo_id = data[6, 32].unpack1('H*')

    if HASH_ALGOS[hash_id]
      @hash_algo = HASH_ALGOS[hash_id][:name]
      @hash_size = HASH_ALGOS[hash_id][:size]
    end

    puts "#{BOLD}#{CYAN}▶ STREAM START#{RESET}"
    puts "  #{DIM}version:#{RESET}  #{WHITE}#{version}#{RESET}"
    puts "  #{DIM}hash:#{RESET}     #{WHITE}#{@hash_algo}#{RESET}"
    puts "  #{DIM}features:#{RESET} #{WHITE}0x#{features.to_s(16).rjust(8, '0')}#{RESET}"
    puts "  #{DIM}repo:#{RESET}     #{BRIGHT_BLACK}#{repo_id[0, 16]}...#{RESET}"
    puts
  end

  def handle_batch_start(frame)
    data = frame[:payload]
    seq = data.unpack1('Q>')
    remote_len = data.unpack1('x8 N')
    remote = data[12, remote_len]
    started_ns = data.unpack1("x#{12 + remote_len} Q>")

    @batch_start_time = started_ns

    time_str = format_time_ns(started_ns)

    puts "#{BOLD}#{GREEN}┏━━ BATCH ##{seq}#{RESET} #{DIM}started #{time_str}#{RESET}"
    puts "#{GREEN}┃#{RESET}  #{DIM}remote:#{RESET} #{YELLOW}#{remote}#{RESET}"
  end

  def handle_batch_end(frame)
    data = frame[:payload]
    seq = data.unpack1('Q>')
    ended_ns = data.unpack1('x8 Q>')
    ref_updates = data.unpack1('x16 N')
    packs = data.unpack1('x20 N')
    objects = data.unpack1('x24 N')
    status = data.unpack1('x28 C')

    duration_ms = @batch_start_time ? (ended_ns - @batch_start_time) / 1_000_000.0 : 0
    status_str = status == 0 ? "#{GREEN}OK#{RESET}" : "#{RED}ERROR#{RESET}"

    puts "#{GREEN}┃#{RESET}"
    puts "#{GREEN}┗━━#{RESET} #{BOLD}#{status_str}#{RESET} #{DIM}in#{RESET} #{CYAN}#{format_duration(duration_ms)}#{RESET}"
    puts "    #{DIM}refs:#{RESET} #{WHITE}#{ref_updates}#{RESET}  #{DIM}packs:#{RESET} #{WHITE}#{packs}#{RESET}  #{DIM}objects:#{RESET} #{WHITE}#{objects}#{RESET}"
    puts
  end

  def handle_ref_update(frame)
    data = frame[:payload]
    offset = 0

    refname_len = data.unpack1('N')
    offset += 4
    refname = data[offset, refname_len]
    offset += refname_len

    old_oid = data[offset, @hash_size].unpack1('H*')
    offset += @hash_size
    new_oid = data[offset, @hash_size].unpack1('H*')
    offset += @hash_size

    flags = data.unpack1("x#{offset} n")

    flag_strs = REF_FLAGS.select { |bit, _| (flags & bit) != 0 }.values
    flag_display = flag_strs.empty? ? '' : " #{BRIGHT_BLACK}[#{flag_strs.join(', ')}]#{RESET}"

    # Determine the type of update
    is_create = (flags & 0x0001) != 0
    is_delete = (flags & 0x0002) != 0
    zero_oid = '0' * (@hash_size * 2)

    if is_create || old_oid == zero_oid
      symbol = "#{BRIGHT_GREEN}+#{RESET}"
      oid_display = "#{BRIGHT_GREEN}#{short_oid(new_oid)}#{RESET}"
    elsif is_delete || new_oid == zero_oid
      symbol = "#{BRIGHT_RED}-#{RESET}"
      oid_display = "#{BRIGHT_RED}#{short_oid(old_oid)}#{RESET}"
    else
      symbol = "#{BRIGHT_YELLOW}~#{RESET}"
      oid_display = "#{DIM}#{short_oid(old_oid)}#{RESET} → #{BRIGHT_YELLOW}#{short_oid(new_oid)}#{RESET}"
    end

    puts "#{GREEN}┃#{RESET}  #{symbol} #{BOLD}#{refname}#{RESET}"
    puts "#{GREEN}┃#{RESET}    #{oid_display}#{flag_display}"
  end

  def handle_pack_add(frame)
    data = frame[:payload]
    offset = 0

    pack_id = data[offset, @hash_size].unpack1('H*')
    offset += @hash_size
    idx_id = data[offset, @hash_size].unpack1('H*')
    offset += @hash_size

    count = data.unpack1("x#{offset} N")
    offset += 4
    size_bytes = data.unpack1("x#{offset} Q>")
    offset += 8

    path_len = data.unpack1("x#{offset} N")
    offset += 4
    path = data[offset, path_len]
    offset += path_len

    source = data.unpack1("x#{offset} C")
    source_str = source == 1 ? 'fetch' : "source=#{source}"

    puts "#{GREEN}┃#{RESET}"
    puts "#{GREEN}┃#{RESET}  #{BOLD}#{BLUE}📦 PACK#{RESET} #{DIM}#{short_oid(pack_id)}#{RESET}"
    puts "#{GREEN}┃#{RESET}    #{DIM}objects:#{RESET} #{WHITE}#{count}#{RESET}  #{DIM}size:#{RESET} #{WHITE}#{format_bytes(size_bytes)}#{RESET}  #{DIM}(#{source_str})#{RESET}"
  end

  def handle_pack_data(frame)
    data = frame[:payload]
    offset = 0

    pack_id = data[offset, @hash_size].unpack1('H*')
    offset += @hash_size

    size = data.unpack1("x#{offset} Q>")
    # Skip the actual data (4-byte length prefix + data)

    puts "#{GREEN}┃#{RESET}    #{DIM}↳ pack data:#{RESET} #{CYAN}#{format_bytes(size)}#{RESET}"
  end

  def handle_idx_blob(frame)
    data = frame[:payload]
    offset = 0

    pack_id = data[offset, @hash_size].unpack1('H*')
    offset += @hash_size

    size = data.unpack1("x#{offset} Q>")

    puts "#{GREEN}┃#{RESET}    #{DIM}↳ idx data:#{RESET}  #{CYAN}#{format_bytes(size)}#{RESET}"
  end

  def handle_heartbeat(frame)
    data = frame[:payload]
    now_ns = data.unpack1('Q>')
    time_str = format_time_ns(now_ns)

    puts "#{DIM}#{BRIGHT_BLACK}💓 heartbeat #{time_str}#{RESET}"
  end

  def handle_error(frame)
    data = frame[:payload]
    code = data.unpack1('N')
    msg_len = data.unpack1('x4 N')
    message = data[8, msg_len]

    puts "#{BOLD}#{RED}✗ ERROR#{RESET} #{DIM}code=#{code}#{RESET}"
    puts "  #{RED}#{message}#{RESET}"
    puts
  end

  def handle_object_in_pack(frame)
    data = frame[:payload]
    offset = 0

    pack_id = data[offset, @hash_size].unpack1('H*')
    offset += @hash_size
    obj_id = data[offset, @hash_size].unpack1('H*')
    offset += @hash_size
    obj_offset = data.unpack1("x#{offset} Q>")

    puts "#{GREEN}┃#{RESET}      #{DIM}obj#{RESET} #{BRIGHT_BLACK}#{short_oid(obj_id)}#{RESET} #{DIM}@#{obj_offset}#{RESET}"
  end

  def handle_unknown(frame)
    puts "#{YELLOW}? unknown event 0x#{frame[:event_type].to_s(16).rjust(2, '0')}#{RESET} #{DIM}(#{frame[:length]} bytes)#{RESET}"
  end

  # Helpers

  def short_oid(oid)
    oid[0, 12]
  end

  def format_time_ns(ns)
    t = Time.at(ns / 1_000_000_000, (ns % 1_000_000_000) / 1000)
    t.strftime('%H:%M:%S')
  end

  def format_duration(ms)
    if ms < 1000
      "#{ms.round(1)}ms"
    elsif ms < 60_000
      "#{(ms / 1000.0).round(2)}s"
    else
      "#{(ms / 60_000.0).round(1)}m"
    end
  end

  def format_bytes(bytes)
    if bytes < 1024
      "#{bytes} B"
    elsif bytes < 1024 * 1024
      "#{(bytes / 1024.0).round(1)} KB"
    elsif bytes < 1024 * 1024 * 1024
      "#{(bytes / (1024.0 * 1024)).round(1)} MB"
    else
      "#{(bytes / (1024.0 * 1024 * 1024)).round(2)} GB"
    end
  end
end

# Run it
if __FILE__ == $0
  if ARGV.include?('-h') || ARGV.include?('--help')
    puts "Usage: git replicate | #{$0}"
    puts "       #{$0} < replicate.bin"
    puts
    puts "Reads git-replicate binary protocol from STDIN and displays"
    puts "a colorful streaming log view (metadata only, no pack contents)."
    exit 0
  end

  ReplicateViewer.new.run
end
