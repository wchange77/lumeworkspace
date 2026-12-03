// SPDX-License-Identifier: GPL-3.0-only
using LumeSpatial.Core;
using Xunit;

namespace LumeSpatial.Tests;

public class GlassesProfileTests
{
    [Fact]
    public void ParsesHexStringsAndNames()
    {
        var p = GlassesProfile.Parse("""
            {"hidVid":"0x1234","hidPid":"0xABCD","hidInterface":"mi_00",
             "displayIds":["gls0001"],"displayNames":{"GLS0001":"Test Glasses"}}
            """);
        Assert.Equal(0x1234, p.HidVid);
        Assert.Equal(0xABCD, p.HidPid);
        Assert.True(p.HasHid);
        Assert.True(p.IsGlassesId("GLS0001"));
        Assert.Equal("Test Glasses", p.DisplayName("gls0001"));
        Assert.Equal("OTHER01", p.DisplayName("OTHER01"));
    }

    [Fact]
    public void EmptyProfileRecognisesNothing()
    {
        Assert.False(GlassesProfile.Empty.HasHid);
        Assert.False(GlassesProfile.Empty.IsGlassesId("GLS0001"));
    }
}
