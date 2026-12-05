#include "hexproto.h"

#include <iostream>
#include <thread>

using namespace std;

int main()
{
    HexProto::Raw raw1 = {0xAA, 0x55, 0x02, 0x01, 0xAA, 0x55, 0x01};
    HexProto::Raw raw2 = {0x0A, 0x02, 0x01, 0x02, 0x03, 0x04, 0x16, 0, 0xAA, 0x55, 0x02, 6, 1, 0x08, 3};

    HexProto::Processor processor(
        HexProto::Id(1), [](const HexProto::Raw& raw) -> void { cout << "Sender " << HexProto::Dump(raw) << endl; },
        [](const HexProto::Raw& raw) -> HexProto::Raw {
            cout << "on query " << HexProto::Dump(raw) << endl;
            return HexProto::Raw{1, 2, 3};
        },
        [](const HexProto::Raw& raw) -> HexProto::Raw {
            cout << "on response " << HexProto::Dump(raw) << endl;
            return HexProto::Raw{4, 5, 6};
        });

    processor.Process(raw1);
    processor.Process(raw2);
    processor.Process(HexProto::Raw{0, 1, 0xAA, 0x55, 0x02, 7, 2, 0, 0x0a});
    return 0;
}