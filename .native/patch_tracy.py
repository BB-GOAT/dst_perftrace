from pathlib import Path
import shutil
import sys

source, destination = map(Path, sys.argv[1:])
shutil.copytree(source, destination, dirs_exist_ok=True)
file = destination / 'client/TracyProfiler.cpp'
text = file.read_text(encoding='utf-8')

def replace_once(old, new):
    global text
    if text.count(old) != 1:
        raise RuntimeError(f'Tracy 0.11.1 patch anchor mismatch: {old[:90]}')
    text = text.replace(old, new)

replace_once('#include "TracyProfiler.hpp"', '#include "TracyProfiler.hpp"\n#include "bridge.hpp"')
replace_once('    , m_samplingPeriod( 0 )', '    , m_samplingPeriod( 1000000 )')
replace_once('        const auto frameData = DecodeCallstackPtr( si.ptr );',
    '        CallstackEntryData frameData;\n'
    '        if( !DCP_DecodeFrame( si.ptr, frameData ) ) frameData = DecodeCallstackPtr( si.ptr );')
replace_once('        const auto sym = DecodeSymbolAddress( si.ptr );',
    '        CallstackSymbolData sym;\n'
    '        if( !DCP_DecodeSymbol( si.ptr, sym ) ) sym = DecodeSymbolAddress( si.ptr );')
replace_once('void Profiler::HandleSymbolCodeQuery( uint64_t symbol, uint32_t size )\n{',
    'void Profiler::HandleSymbolCodeQuery( uint64_t symbol, uint32_t size )\n{\n'
    '    // Lua 符号地址只作身份标识，不是可反汇编的机器码\n'
    '    if( DCP_IsSymbol( symbol ) ) { AckSymbolCodeNotAvailable(); return; }')
# 绑定成功后即持有端口，避免先探测空闲再绑定产生竞争
replace_once("""#ifdef TRACY_DATA_PORT
    const bool dataPortSearch = false;
    auto dataPort = m_userPort != 0 ? m_userPort : TRACY_DATA_PORT;
#else
    const bool dataPortSearch = m_userPort == 0;
    auto dataPort = m_userPort != 0 ? m_userPort : 8086;
#endif""", "    uint32_t dataPort = 8087;")
replace_once("""    if( !dataPortSearch )
    {
        isListening = listen.Listen( dataPort, 4 );
    }
    else
    {
        for( uint32_t i=0; i<20; i++ )
        {
            if( listen.Listen( dataPort+i, 4 ) )
            {
                dataPort += i;
                isListening = true;
                break;
            }
        }
    }""", """    for( ; dataPort <= 65535; ++dataPort )
    {
        if( listen.Listen( static_cast<uint16_t>( dataPort ), 4 ) )
        {
            isListening = true;
            break;
        }
    }""")
# 失败也必须通知启动线程，避免耗尽候选端口后一直等待
replace_once("""    if( !isListening )
    {
        for(;;)""", """    if( !isListening )
    {
        DCP_SetListenPort( 0 );
        for(;;)""")
replace_once("""#ifndef TRACY_NO_BROADCAST
    m_broadcast = (UdpBroadcast*)tracy_malloc( sizeof( UdpBroadcast ) );""", """    DCP_SetListenPort( static_cast<uint16_t>( dataPort ) );

#ifndef TRACY_NO_BROADCAST
    m_broadcast = (UdpBroadcast*)tracy_malloc( sizeof( UdpBroadcast ) );""")
file.write_text(text, encoding='utf-8')
